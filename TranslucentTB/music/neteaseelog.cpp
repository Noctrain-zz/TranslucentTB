#include "neteaseelog.hpp"

#include <Windows.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <vector>
#include <wil/resource.h>

namespace {
	// UTF-8 bytes for Chinese markers written by NetEase Cloud Music 3.x into cloudmusic.elog
	constexpr std::string_view MARKER_PLAYING = "\xE3\x80\x90playing\xE3\x80\x91"; // 【playing】
	constexpr std::string_view MARKER_LOAD_DONE = "native\xE6\x92\xAD\xE6\x94\xBE\xE8\xB5\x84\xE6\xBA\x90load\xE5\xAE\x8C\xE6\x88\x90\xEF\xBC\x8C\xE5\xBC\x80\xE5\xA7\x8B\xE6\x92\xAD\xE6\x94\xBE"; // native播放资源load完成，开始播放
	constexpr std::string_view MARKER_NATIVE_STATE = "\"native\xE6\x92\xAD\xE6\x94\xBEstate\","; // "native播放state",
	constexpr std::string_view MARKER_SET_POS = "\"setPlayingPosition\",";
	constexpr std::string_view MARKER_CHECK_PRIV = "\"checkPlayPrivilege\",";
	constexpr std::string_view MARKER_PLAY_END = "native\xE6\x92\xAD\xE6\x94\xBE\xE7\xBB\x93\xE6\x9D\x9F---"; // native播放结束---
	constexpr std::string_view MARKER_EXIT_APP = "\"actionId\":\"exitApp\"";

	constexpr uint64_t INITIAL_TAIL_WINDOW = 1024ULL * 1024ULL; // 1 MB tail scan on startup
	constexpr uint64_t MAX_INCREMENTAL_READ = 2ULL * 1024ULL * 1024ULL;
}

NetEaseElogTracker::NetEaseElogTracker()
{
	// Build 256-byte lookup table for cloudmusic.elog byte obfuscation
	for (uint32_t b = 0; b < 256; ++b)
	{
		const uint32_t high = b >> 4;
		const uint32_t low = b & 0x0Fu;
		const uint32_t hexDigit = (high ^ ((low + 8u) & 0x0Fu)) & 0x0Fu;
		const uint32_t restored = (hexDigit << 4) + ((b >> 6) << 2) + ((~high) & 3u);
		m_DecodeTable[b] = static_cast<uint8_t>(restored & 0xFFu);
	}

	wchar_t localAppData[MAX_PATH] {};
	const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
	if (len > 0 && len < MAX_PATH)
	{
		m_ElogPath = std::wstring(localAppData, len) + L"\\NetEase\\CloudMusic\\cloudmusic.elog";
	}
}

void NetEaseElogTracker::Reset() noexcept
{
	m_TrackedPid = 0;
	m_LastFileOffset = 0;
	m_Initialized = false;
	m_PartialLine.clear();
	m_SongDurations.clear();
	m_State = {};
}

bool NetEaseElogTracker::ParseHeader(std::string_view line, DWORD &outPid, uint64_t &outTickMs) noexcept
{
	// Format: [pid:tid:MMDD/HHMMSS:tickMs:LEVEL:src(line)] ...
	if (line.size() < 20 || line[0] != '[')
	{
		return false;
	}

	const size_t c1 = line.find(':', 1);
	if (c1 == std::string_view::npos || c1 <= 1) return false;
	const size_t c2 = line.find(':', c1 + 1);
	if (c2 == std::string_view::npos) return false;
	const size_t c3 = line.find(':', c2 + 1);
	if (c3 == std::string_view::npos) return false;
	const size_t c4 = line.find(':', c3 + 1);
	if (c4 == std::string_view::npos || c4 <= c3 + 1) return false;

	uint32_t pid = 0;
	const auto pidRes = std::from_chars(line.data() + 1, line.data() + c1, pid);
	if (pidRes.ec != std::errc {} || pidRes.ptr != line.data() + c1)
	{
		return false;
	}

	uint64_t tickMs = 0;
	const auto tickRes = std::from_chars(line.data() + c3 + 1, line.data() + c4, tickMs);
	if (tickRes.ec != std::errc {} || tickRes.ptr != line.data() + c4)
	{
		return false;
	}

	outPid = pid;
	outTickMs = tickMs;
	return true;
}

int64_t NetEaseElogTracker::ParseSongIdField(std::string_view text, std::string_view key) noexcept
{
	const size_t pos = text.find(key);
	if (pos == std::string_view::npos)
	{
		return 0;
	}
	size_t i = pos + key.size();
	while (i < text.size() && (text[i] == ' ' || text[i] == ':' || text[i] == '"'))
	{
		++i;
	}
	int64_t id = 0;
	const auto res = std::from_chars(text.data() + i, text.data() + text.size(), id);
	if (res.ec == std::errc {} && id > 0)
	{
		return id;
	}
	return 0;
}

int64_t NetEaseElogTracker::ParseInt64Field(std::string_view text, std::string_view key) noexcept
{
	const size_t pos = text.find(key);
	if (pos == std::string_view::npos)
	{
		return 0;
	}
	size_t i = pos + key.size();
	while (i < text.size() && (text[i] == ' ' || text[i] == ':' || text[i] == '"'))
	{
		++i;
	}
	int64_t val = 0;
	const auto res = std::from_chars(text.data() + i, text.data() + text.size(), val);
	if (res.ec == std::errc {} && val >= 0)
	{
		return val;
	}
	return 0;
}

void NetEaseElogTracker::ProcessLine(std::string_view line, DWORD targetPid, uint64_t nowTickMs)
{
	DWORD pid = 0;
	uint64_t tickMs = 0;
	if (!ParseHeader(line, pid, tickMs))
	{
		return;
	}

	// Only accept events from the live cloudmusic.exe PID and current OS boot uptime
	if (pid != targetPid || tickMs > nowTickMs + 5000)
	{
		return;
	}

	if (line.find(MARKER_EXIT_APP) != std::string_view::npos)
	{
		m_State.Valid = false;
		m_State.IsPlaying = false;
		return;
	}

	if (line.find(MARKER_PLAYING) == std::string_view::npos)
	{
		return;
	}

	// 1. Track metadata (duration) from checkPlayPrivilege
	if (line.find(MARKER_CHECK_PRIV) != std::string_view::npos)
	{
		const int64_t id = ParseSongIdField(line, "\"id\":");
		const int64_t dur = ParseInt64Field(line, "\"duration\":");
		if (id > 0 && dur > 0)
		{
			if (m_SongDurations.size() > 256)
			{
				m_SongDurations.clear();
			}
			m_SongDurations[id] = dur;
			if (m_State.Valid && m_State.SongId == id && m_State.DurationMs <= 0)
			{
				m_State.DurationMs = dur;
			}
		}
		return;
	}

	// 2. Track loaded & playback started
	if (line.find(MARKER_LOAD_DONE) != std::string_view::npos)
	{
		const int64_t songId = ParseSongIdField(line, "\"songId\":");
		if (songId > 0)
		{
			m_State.Valid = true;
			m_State.SongId = songId;
			m_State.IsPlaying = true;
			m_State.BasePositionMs = 0;
			m_State.BaseTickMs = tickMs;
			const auto it = m_SongDurations.find(songId);
			m_State.DurationMs = (it != m_SongDurations.end()) ? it->second : 0;
		}
		return;
	}

	// 3. Seek / timeline position jump ("setPlayingPosition",184.24)
	if (const size_t posIdx = line.find(MARKER_SET_POS); posIdx != std::string_view::npos)
	{
		const size_t numStart = posIdx + MARKER_SET_POS.size();
		if (numStart < line.size())
		{
			std::string numStr(line.substr(numStart, std::min<size_t>(24, line.size() - numStart)));
			char *endPtr = nullptr;
			const double seconds = std::strtod(numStr.c_str(), &endPtr);
			if (endPtr != numStr.c_str() && std::isfinite(seconds) && seconds >= 0.0)
			{
				int64_t posMs = static_cast<int64_t>(std::llround(seconds * 1000.0));
				if (m_State.DurationMs > 0)
				{
					posMs = std::min(posMs, m_State.DurationMs);
				}
				m_State.BasePositionMs = posMs;
				m_State.BaseTickMs = tickMs;
			}
		}
		return;
	}

	// 4. Native play/pause state transition ("native播放state",1,"507933277_QU0VGZ")
	if (const size_t stIdx = line.find(MARKER_NATIVE_STATE); stIdx != std::string_view::npos)
	{
		const size_t valStart = stIdx + MARKER_NATIVE_STATE.size();
		int stateVal = 0;
		const auto res = std::from_chars(line.data() + valStart, line.data() + line.size(), stateVal);
		if (res.ec != std::errc {})
		{
			return;
		}

		// Optional playId "<songId>_<rand>"
		int64_t playSongId = 0;
		const size_t quote1 = line.find('"', static_cast<size_t>(res.ptr - line.data()));
		if (quote1 != std::string_view::npos && quote1 + 1 < line.size())
		{
			int64_t parsedId = 0;
			const auto idRes = std::from_chars(line.data() + quote1 + 1, line.data() + line.size(), parsedId);
			if (idRes.ec == std::errc {} && parsedId > 0)
			{
				playSongId = parsedId;
			}
		}

		if (playSongId > 0 && (!m_State.Valid || m_State.SongId != playSongId))
		{
			m_State.Valid = true;
			m_State.SongId = playSongId;
			m_State.BasePositionMs = 0;
			m_State.BaseTickMs = tickMs;
			const auto it = m_SongDurations.find(playSongId);
			m_State.DurationMs = (it != m_SongDurations.end()) ? it->second : 0;
			m_State.IsPlaying = (stateVal == 1);
			return;
		}

		if (!m_State.Valid)
		{
			return;
		}

		if (stateVal == 1) // Playing
		{
			if (!m_State.IsPlaying)
			{
				m_State.BaseTickMs = tickMs;
				m_State.IsPlaying = true;
			}
			else if (m_State.BasePositionMs == 0 && tickMs >= m_State.BaseTickMs && (tickMs - m_State.BaseTickMs) < 1500)
			{
				// Refine start tick to the exact moment native playback entered Playing state
				m_State.BaseTickMs = tickMs;
			}
		}
		else if (stateVal == 2) // Paused
		{
			if (m_State.IsPlaying)
			{
				if (tickMs >= m_State.BaseTickMs)
				{
					m_State.BasePositionMs += static_cast<int64_t>(tickMs - m_State.BaseTickMs);
				}
				if (m_State.DurationMs > 0)
				{
					m_State.BasePositionMs = std::min(m_State.BasePositionMs, m_State.DurationMs);
				}
				m_State.BaseTickMs = tickMs;
				m_State.IsPlaying = false;
			}
		}
		return;
	}

	// 5. Track playback ended
	if (line.find(MARKER_PLAY_END) != std::string_view::npos)
	{
		if (m_State.Valid && m_State.IsPlaying)
		{
			if (tickMs >= m_State.BaseTickMs)
			{
				m_State.BasePositionMs += static_cast<int64_t>(tickMs - m_State.BaseTickMs);
			}
			if (m_State.DurationMs > 0)
			{
				m_State.BasePositionMs = std::min(m_State.BasePositionMs, m_State.DurationMs);
			}
			m_State.BaseTickMs = tickMs;
			m_State.IsPlaying = false;
		}
	}
}

bool NetEaseElogTracker::Poll(DWORD targetPid)
{
	if (targetPid == 0 || m_ElogPath.empty())
	{
		Reset();
		return false;
	}

	if (m_TrackedPid != targetPid)
	{
		Reset();
		m_TrackedPid = targetPid;
	}

	wil::unique_hfile file(CreateFileW(
		m_ElogPath.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		nullptr));
	if (!file)
	{
		return false;
	}

	LARGE_INTEGER fileSizeLi {};
	if (!GetFileSizeEx(file.get(), &fileSizeLi) || fileSizeLi.QuadPart <= 0)
	{
		return m_State.Valid;
	}

	const uint64_t fileSize = static_cast<uint64_t>(fileSizeLi.QuadPart);
	bool skipFirstLine = false;

	if (!m_Initialized || fileSize < m_LastFileOffset)
	{
		m_Initialized = true;
		m_PartialLine.clear();
		m_State = {};
		if (fileSize > INITIAL_TAIL_WINDOW)
		{
			m_LastFileOffset = fileSize - INITIAL_TAIL_WINDOW;
			skipFirstLine = true;
		}
		else
		{
			m_LastFileOffset = 0;
		}
	}

	if (fileSize == m_LastFileOffset)
	{
		return m_State.Valid;
	}

	uint64_t toRead = fileSize - m_LastFileOffset;
	if (toRead > MAX_INCREMENTAL_READ)
	{
		m_LastFileOffset = fileSize - INITIAL_TAIL_WINDOW;
		toRead = INITIAL_TAIL_WINDOW;
		m_PartialLine.clear();
		skipFirstLine = true;
	}

	LARGE_INTEGER seekPos {};
	seekPos.QuadPart = static_cast<LONGLONG>(m_LastFileOffset);
	if (!SetFilePointerEx(file.get(), seekPos, nullptr, FILE_BEGIN))
	{
		return m_State.Valid;
	}

	std::vector<uint8_t> raw(static_cast<size_t>(toRead));
	DWORD bytesRead = 0;
	if (!ReadFile(file.get(), raw.data(), static_cast<DWORD>(toRead), &bytesRead, nullptr) || bytesRead == 0)
	{
		return m_State.Valid;
	}

	m_LastFileOffset += bytesRead;

	// Decode obfuscated bytes in-place via lookup table
	std::string decoded;
	decoded.reserve(m_PartialLine.size() + bytesRead);
	decoded.append(m_PartialLine);
	m_PartialLine.clear();

	const size_t baseLen = decoded.size();
	decoded.resize(baseLen + bytesRead);
	for (DWORD i = 0; i < bytesRead; ++i)
	{
		decoded[baseLen + i] = static_cast<char>(m_DecodeTable[raw[i]]);
	}

	const uint64_t nowTickMs = GetTickCount64();
	size_t start = 0;
	if (skipFirstLine)
	{
		const size_t firstNl = decoded.find('\n');
		if (firstNl == std::string::npos)
		{
			return m_State.Valid;
		}
		start = firstNl + 1;
	}

	while (start < decoded.size())
	{
		const size_t nl = decoded.find('\n', start);
		if (nl == std::string::npos)
		{
			// Retain incomplete trailing line until flushed
			if (decoded.size() - start <= 16384)
			{
				m_PartialLine.assign(decoded.data() + start, decoded.size() - start);
			}
			break;
		}

		size_t lineLen = nl - start;
		if (lineLen > 0 && decoded[start + lineLen - 1] == '\r')
		{
			--lineLen;
		}

		ProcessLine(std::string_view(decoded.data() + start, lineLen), targetPid, nowTickMs);
		start = nl + 1;
	}

	return m_State.Valid;
}

int64_t NetEaseElogTracker::GetCurrentPositionMs() const noexcept
{
	if (!m_State.Valid)
	{
		return 0;
	}

	int64_t pos = m_State.BasePositionMs;
	if (m_State.IsPlaying)
	{
		const uint64_t nowTick = GetTickCount64();
		if (nowTick > m_State.BaseTickMs)
		{
			pos += static_cast<int64_t>(nowTick - m_State.BaseTickMs);
		}
	}

	if (m_State.DurationMs > 0)
	{
		pos = std::min(pos, m_State.DurationMs);
	}
	return std::max<int64_t>(0, pos);
}
