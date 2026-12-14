#include "lyricsprovider.hpp"

#include <Windows.h>
#include <winhttp.h>
#include <algorithm>
#include <cwctype>
#include <format>
#include <rapidjson/document.h>
#include <thread>
#include <wil/resource.h>

namespace {
	struct WinHttpCloser {
		static void close(HINTERNET handle) noexcept
		{
			if (handle)
			{
				WinHttpCloseHandle(handle);
			}
		}
	};

	using unique_hinternet = wil::unique_any<HINTERNET, decltype(&WinHttpCloser::close), WinHttpCloser::close>;

	std::wstring TrimWhitespace(std::wstring_view sv)
	{
		size_t start = 0;
		while (start < sv.size() && std::iswspace(sv[start]))
		{
			++start;
		}
		size_t end = sv.size();
		while (end > start && std::iswspace(sv[end - 1]))
		{
			--end;
		}
		return std::wstring(sv.substr(start, end - start));
	}

	std::wstring ToLowerCopy(std::wstring_view sv)
	{
		std::wstring out;
		out.reserve(sv.size());
		for (wchar_t ch : sv)
		{
			out.push_back(static_cast<wchar_t>(std::towlower(ch)));
		}
		return out;
	}
}

LyricsProvider::LyricsProvider()
	: m_State(std::make_shared<SharedState>())
{
}

LyricsProvider::~LyricsProvider()
{
	m_State->Destroyed.store(true, std::memory_order_release);
	m_State->Generation.fetch_add(1, std::memory_order_acq_rel);
}

void LyricsProvider::CancelPending() noexcept
{
	m_State->Generation.fetch_add(1, std::memory_order_acq_rel);
}

uint64_t LyricsProvider::RequestLyrics(std::wstring title, std::wstring artist, int64_t durationMs, bool needCover, Callback callback, int64_t neteaseSongId)
{
	auto state = m_State;
	const uint64_t gen = state->Generation.fetch_add(1, std::memory_order_acq_rel) + 1;
	if (title.empty() && neteaseSongId <= 0)
	{
		if (callback)
		{
			callback(gen, {});
		}
		return gen;
	}

	const std::wstring cacheKey = (neteaseSongId > 0)
		? std::format(L"ncm:{}", neteaseSongId)
		: (title + L"\n" + artist);
	{
		std::scoped_lock lock(state->CacheMutex);
		if (const auto it = state->Cache.find(cacheKey); it != state->Cache.end())
		{
			if (!needCover || !it->second.CoverBytes.empty())
			{
				if (callback)
				{
					callback(gen, it->second);
				}
				return gen;
			}
		}
	}

	std::thread([state = std::move(state), gen, title = std::move(title), artist = std::move(artist), durationMs, needCover, neteaseSongId, cacheKey, callback = std::move(callback)]() mutable
	{
		try
		{
			if (state->Destroyed.load(std::memory_order_acquire) || state->Generation.load(std::memory_order_acquire) != gen)
			{
				return;
			}

			LyricFetchResult result;
			if (neteaseSongId > 0)
			{
				if (auto byId = FetchFromNetEaseById(neteaseSongId, durationMs, needCover))
				{
					result = std::move(*byId);
				}
			}
			else if (auto netease = FetchFromNetEase(title, artist, durationMs, needCover))
			{
				result = std::move(*netease);
			}

			if (!result.Lyrics.HasSynced && !title.empty() && !state->Destroyed.load(std::memory_order_acquire) && state->Generation.load(std::memory_order_acquire) == gen)
			{
				if (auto lrclib = FetchFromLrcLib(title, artist, durationMs); lrclib && lrclib->HasSynced)
				{
					result.Lyrics = std::move(*lrclib);
				}
			}

			if (state->Destroyed.load(std::memory_order_acquire))
			{
				return;
			}

			{
				std::scoped_lock lock(state->CacheMutex);
				if (state->Cache.size() > 96)
				{
					state->Cache.clear();
				}
				state->Cache[cacheKey] = result;
			}

			if (!state->Destroyed.load(std::memory_order_acquire) && state->Generation.load(std::memory_order_acquire) == gen && callback)
			{
				callback(gen, std::move(result));
			}
		}
		catch (...)
		{
		}
	}).detach();

	return gen;
}

std::wstring LyricsProvider::Utf8ToWide(const std::string &utf8)
{
	if (utf8.empty())
	{
		return {};
	}
	const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
	if (len <= 0)
	{
		return {};
	}
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
	return out;
}

std::string LyricsProvider::WideToUtf8(const std::wstring &wide)
{
	if (wide.empty())
	{
		return {};
	}
	const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
	if (len <= 0)
	{
		return {};
	}
	std::string out(static_cast<size_t>(len), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
	return out;
}

std::wstring LyricsProvider::UrlEncode(const std::wstring &text)
{
	const std::string utf8 = WideToUtf8(text);
	static constexpr wchar_t hex[] = L"0123456789ABCDEF";
	std::wstring encoded;
	encoded.reserve(utf8.size() * 3);
	for (unsigned char c : utf8)
	{
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
			c == '-' || c == '_' || c == '.' || c == '~')
		{
			encoded.push_back(static_cast<wchar_t>(c));
		}
		else
		{
			encoded.push_back(L'%');
			encoded.push_back(hex[(c >> 4) & 0xF]);
			encoded.push_back(hex[c & 0xF]);
		}
	}
	return encoded;
}

std::wstring LyricsProvider::CleanQueryToken(const std::wstring &text)
{
	std::wstring cleaned = TrimWhitespace(text);
	for (wchar_t &ch : cleaned)
	{
		if (ch == L'\r' || ch == L'\n' || ch == L'\t')
		{
			ch = L' ';
		}
	}
	return cleaned;
}

std::string LyricsProvider::HttpGetRaw(const std::wstring &host, const std::wstring &path, bool useHttps, const std::wstring &extraHeaders)
{
	unique_hinternet session(WinHttpOpen(
		L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) TranslucentTB/MusicWidget",
		WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
		WINHTTP_NO_PROXY_NAME,
		WINHTTP_NO_PROXY_BYPASS,
		0));
	if (!session)
	{
		return {};
	}

	WinHttpSetTimeouts(session.get(), 3500, 3500, 4000, 5000);

	const INTERNET_PORT port = useHttps ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
	unique_hinternet connect(WinHttpConnect(session.get(), host.c_str(), port, 0));
	if (!connect)
	{
		return {};
	}

	const DWORD flags = useHttps ? WINHTTP_FLAG_SECURE : 0;
	unique_hinternet request(WinHttpOpenRequest(
		connect.get(),
		L"GET",
		path.c_str(),
		nullptr,
		WINHTTP_NO_REFERER,
		WINHTTP_DEFAULT_ACCEPT_TYPES,
		flags));
	if (!request)
	{
		return {};
	}

	if (!extraHeaders.empty())
	{
		WinHttpAddRequestHeaders(request.get(), extraHeaders.c_str(), static_cast<DWORD>(extraHeaders.size()), WINHTTP_ADDREQ_FLAG_ADD);
	}

	if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
	{
		return {};
	}

	if (!WinHttpReceiveResponse(request.get(), nullptr))
	{
		return {};
	}

	DWORD statusCode = 0;
	DWORD statusSize = sizeof(statusCode);
	if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX) || statusCode != 200)
	{
		return {};
	}

	std::string body;
	constexpr size_t maxBytes = 2 * 1024 * 1024;
	while (body.size() < maxBytes)
	{
		DWORD available = 0;
		if (!WinHttpQueryDataAvailable(request.get(), &available) || available == 0)
		{
			break;
		}
		const size_t chunk = std::min<size_t>(available, maxBytes - body.size());
		const size_t offset = body.size();
		body.resize(offset + chunk);
		DWORD bytesRead = 0;
		if (!WinHttpReadData(request.get(), body.data() + offset, static_cast<DWORD>(chunk), &bytesRead))
		{
			return {};
		}
		body.resize(offset + bytesRead);
		if (bytesRead == 0)
		{
			break;
		}
	}

	return body;
}

std::vector<uint8_t> LyricsProvider::HttpGetUrlBytes(const std::wstring &url)
{
	URL_COMPONENTSW comps {};
	comps.dwStructSize = sizeof(comps);
	wchar_t hostBuf[256] {};
	wchar_t pathBuf[1024] {};
	comps.lpszHostName = hostBuf;
	comps.dwHostNameLength = 256;
	comps.lpszUrlPath = pathBuf;
	comps.dwUrlPathLength = 1024;

	if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &comps))
	{
		return {};
	}

	const bool useHttps = (comps.nScheme == INTERNET_SCHEME_HTTPS);
	const std::wstring host(comps.lpszHostName, comps.dwHostNameLength);
	const std::wstring path(comps.lpszUrlPath, comps.dwUrlPathLength);
	const std::string raw = HttpGetRaw(host, path, useHttps);
	if (raw.empty())
	{
		return {};
	}

	return std::vector<uint8_t>(raw.begin(), raw.end());
}

LyricTrack LyricsProvider::ParseLrc(const std::wstring &lrcText)
{
	LyricTrack track;
	if (lrcText.empty())
	{
		return track;
	}

	int64_t globalOffsetMs = 0;
	size_t pos = 0;
	while (pos < lrcText.size())
	{
		size_t lineEnd = lrcText.find(L'\n', pos);
		if (lineEnd == std::wstring::npos)
		{
			lineEnd = lrcText.size();
		}

		std::wstring_view rawLine(lrcText.data() + pos, lineEnd - pos);
		if (!rawLine.empty() && rawLine.back() == L'\r')
		{
			rawLine.remove_suffix(1);
		}
		pos = (lineEnd < lrcText.size()) ? (lineEnd + 1) : lrcText.size();

		std::vector<int64_t> timestamps;
		size_t cursor = 0;
		while (cursor < rawLine.size() && rawLine[cursor] == L'[')
		{
			const size_t closeBracket = rawLine.find(L']', cursor + 1);
			if (closeBracket == std::wstring_view::npos)
			{
				break;
			}
			const std::wstring_view tag = rawLine.substr(cursor + 1, closeBracket - cursor - 1);
			if (tag.starts_with(L"offset:"))
			{
				try
				{
					globalOffsetMs = std::stoll(std::wstring(tag.substr(7)));
				}
				catch (...)
				{
				}
				cursor = closeBracket + 1;
				continue;
			}

			const size_t colon = tag.find(L':');
			if (colon != std::wstring_view::npos && colon > 0)
			{
				bool validDigits = true;
				int64_t minutes = 0;
				for (size_t i = 0; i < colon; ++i)
				{
					if (!std::iswdigit(tag[i]))
					{
						validDigits = false;
						break;
					}
					minutes = minutes * 10 + (tag[i] - L'0');
				}

				if (validDigits)
				{
					const size_t dot = tag.find_first_of(L".:", colon + 1);
					const std::wstring_view secPart = (dot == std::wstring_view::npos)
						? tag.substr(colon + 1)
						: tag.substr(colon + 1, dot - colon - 1);

					int64_t seconds = 0;
					if (secPart.empty())
					{
						validDigits = false;
					}
					for (wchar_t ch : secPart)
					{
						if (!std::iswdigit(ch))
						{
							validDigits = false;
							break;
						}
						seconds = seconds * 10 + (ch - L'0');
					}

					int64_t millis = 0;
					if (validDigits && dot != std::wstring_view::npos && dot + 1 < tag.size())
					{
						const std::wstring_view fracPart = tag.substr(dot + 1);
						int64_t scale = 100;
						for (size_t i = 0; i < fracPart.size() && i < 3; ++i)
						{
							if (!std::iswdigit(fracPart[i]))
							{
								validDigits = false;
								break;
							}
							millis += (fracPart[i] - L'0') * scale;
							scale /= 10;
						}
					}

					if (validDigits)
					{
						const int64_t totalMs = std::max<int64_t>(0, minutes * 60000 + seconds * 1000 + millis + globalOffsetMs);
						timestamps.push_back(totalMs);
					}
				}
			}

			cursor = closeBracket + 1;
		}

		if (timestamps.empty())
		{
			continue;
		}

		const std::wstring text = TrimWhitespace(rawLine.substr(cursor));
		if (text.empty())
		{
			continue;
		}

		for (int64_t ts : timestamps)
		{
			track.Lines.push_back(LyricLine { ts, text });
		}
	}

	if (!track.Lines.empty())
	{
		std::stable_sort(track.Lines.begin(), track.Lines.end(), [](const LyricLine &a, const LyricLine &b)
		{
			return a.TimeMs < b.TimeMs;
		});
		track.HasSynced = true;
	}

	return track;
}

std::wstring LyricsProvider::GetActiveLine(const LyricTrack &track, int64_t positionMs, size_t *outIndex)
{
	auto info = GetActiveLineInfo(track, positionMs, 0);
	if (outIndex)
	{
		*outIndex = info.Index;
	}
	return info.Text;
}

ActiveLyricInfo LyricsProvider::GetActiveLineInfo(const LyricTrack &track, int64_t positionMs, int64_t offsetMs)
{
	ActiveLyricInfo res;
	if (!track.HasSynced || track.Lines.empty())
	{
		return res;
	}

	// Lead slightly (+250ms) so the lyric line transitions crisply right as vocals begin
	const int64_t queryMs = positionMs + 250 + offsetMs;
	auto it = std::upper_bound(track.Lines.begin(), track.Lines.end(), queryMs, [](int64_t ms, const LyricLine &line)
	{
		return ms < line.TimeMs;
	});

	if (it == track.Lines.begin())
	{
		return res;
	}

	const auto cur = std::prev(it);
	res.Index = static_cast<size_t>(cur - track.Lines.begin());
	res.Text = cur->Text;
	res.StartMs = cur->TimeMs;
	if (it != track.Lines.end())
	{
		res.EndMs = it->TimeMs;
	}
	else
	{
		res.EndMs = cur->TimeMs + 5000;
	}
	return res;
}

std::optional<LyricFetchResult> LyricsProvider::FetchFromNetEaseById(int64_t songId, int64_t durationMs, bool needCover)
{
	if (songId <= 0)
	{
		return std::nullopt;
	}

	const std::wstring headers = L"Referer: https://music.163.com/\r\nAccept: application/json\r\n";
	LyricFetchResult res;
	res.DurationMs = durationMs;

	// Fetch synced lyrics directly by exact NetEase songId
	const std::wstring lyricPath = std::format(L"/api/song/lyric?id={}&lv=1&tv=1", songId);
	const std::string lyricJson = HttpGetRaw(L"music.163.com", lyricPath, true, headers);
	if (!lyricJson.empty())
	{
		rapidjson::Document lyricDoc;
		lyricDoc.Parse(lyricJson.c_str(), lyricJson.size());
		if (!lyricDoc.HasParseError() && lyricDoc.IsObject() && lyricDoc.HasMember("lrc") && lyricDoc["lrc"].IsObject())
		{
			const auto &lrcObj = lyricDoc["lrc"];
			if (lrcObj.HasMember("lyric") && lrcObj["lyric"].IsString())
			{
				res.Lyrics = ParseLrc(Utf8ToWide(lrcObj["lyric"].GetString()));
			}
		}
	}

	if (needCover || res.DurationMs <= 0)
	{
		const std::wstring detailPath = std::format(L"/api/song/detail?id={}&ids=%5B{}%5D", songId, songId);
		const std::string detailJson = HttpGetRaw(L"music.163.com", detailPath, true, headers);
		if (!detailJson.empty())
		{
			rapidjson::Document d;
			d.Parse(detailJson.c_str(), detailJson.size());
			if (!d.HasParseError() && d.IsObject() && d.HasMember("songs") && d["songs"].IsArray() && !d["songs"].Empty())
			{
				const auto &s0 = d["songs"][0];
				if (res.DurationMs <= 0 && s0.IsObject() && s0.HasMember("duration") && s0["duration"].IsInt64())
				{
					res.DurationMs = s0["duration"].GetInt64();
				}
				if (needCover && s0.IsObject() && s0.HasMember("album") && s0["album"].IsObject())
				{
					const auto &alb = s0["album"];
					if (alb.HasMember("picUrl") && alb["picUrl"].IsString())
					{
						std::wstring picUrl = Utf8ToWide(alb["picUrl"].GetString());
						if (picUrl.starts_with(L"http://"))
						{
							picUrl.replace(0, 7, L"https://");
						}
						if (!picUrl.empty())
						{
							picUrl += L"?param=128y128";
							res.CoverBytes = HttpGetUrlBytes(picUrl);
						}
					}
				}
			}
		}
	}

	return res;
}

std::optional<LyricFetchResult> LyricsProvider::FetchFromNetEase(const std::wstring &title, const std::wstring &artist, int64_t durationMs, bool needCover)
{
	const std::wstring cleanTitle = CleanQueryToken(title);
	const std::wstring cleanArtist = CleanQueryToken(artist);
	const std::wstring query = cleanArtist.empty() ? cleanTitle : (cleanTitle + L" " + cleanArtist);

	const std::wstring searchPath = L"/api/search/get/web?s=" + UrlEncode(query) + L"&type=1&limit=6";
	const std::wstring headers = L"Referer: https://music.163.com/\r\nAccept: application/json\r\n";

	const std::string searchJson = HttpGetRaw(L"music.163.com", searchPath, true, headers);
	if (searchJson.empty())
	{
		return std::nullopt;
	}

	rapidjson::Document doc;
	doc.Parse(searchJson.c_str(), searchJson.size());
	if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("result") || !doc["result"].IsObject())
	{
		return std::nullopt;
	}

	const auto &resultObj = doc["result"];
	if (!resultObj.HasMember("songs") || !resultObj["songs"].IsArray())
	{
		return std::nullopt;
	}

	const std::wstring lowerTitle = ToLowerCopy(cleanTitle);
	const std::wstring lowerArtist = ToLowerCopy(cleanArtist);

	int64_t bestSongId = -1;
	int64_t bestDurationMs = 0;
	int bestScore = -1000;

	for (const auto &song : resultObj["songs"].GetArray())
	{
		if (!song.IsObject() || !song.HasMember("id") || !song["id"].IsInt64())
		{
			continue;
		}

		const int64_t songId = song["id"].GetInt64();
		int score = 0;

		if (song.HasMember("name") && song["name"].IsString())
		{
			const std::wstring name = ToLowerCopy(Utf8ToWide(song["name"].GetString()));
			if (name == lowerTitle)
			{
				score += 100;
			}
			else if (name.find(lowerTitle) != std::wstring::npos || lowerTitle.find(name) != std::wstring::npos)
			{
				score += 55;
			}

			static constexpr std::wstring_view noisyTags[] = { L"原唱", L"翻唱", L"伴奏", L"cover", L"dj", L"remix" };
			for (const auto tag : noisyTags)
			{
				if (name.find(tag) != std::wstring::npos && lowerTitle.find(tag) == std::wstring::npos)
				{
					score -= 35;
					break;
				}
			}
		}

		if (!lowerArtist.empty() && song.HasMember("artists") && song["artists"].IsArray())
		{
			for (const auto &ar : song["artists"].GetArray())
			{
				if (ar.IsObject() && ar.HasMember("name") && ar["name"].IsString())
				{
					const std::wstring arName = ToLowerCopy(Utf8ToWide(ar["name"].GetString()));
					if (arName == lowerArtist)
					{
						score += 60;
						break;
					}
					else if (!arName.empty() && (lowerArtist.find(arName) != std::wstring::npos || arName.find(lowerArtist) != std::wstring::npos))
					{
						score += 35;
						break;
					}
				}
			}
		}

		int64_t songDur = 0;
		if (song.HasMember("duration") && song["duration"].IsInt64())
		{
			songDur = song["duration"].GetInt64();
			if (durationMs > 0)
			{
				const int64_t diff = std::abs(songDur - durationMs);
				if (diff <= 3000)
				{
					score += 40;
				}
				else if (diff <= 8000)
				{
					score += 20;
				}
			}
		}

		if (score > bestScore)
		{
			bestScore = score;
			bestSongId = songId;
			bestDurationMs = songDur;
		}
	}

	if (bestSongId < 0)
	{
		return std::nullopt;
	}

	return FetchFromNetEaseById(bestSongId, bestDurationMs > 0 ? bestDurationMs : durationMs, needCover);
}

std::optional<LyricTrack> LyricsProvider::FetchFromLrcLib(const std::wstring &title, const std::wstring &artist, int64_t durationMs)
{
	const std::wstring cleanTitle = CleanQueryToken(title);
	const std::wstring cleanArtist = CleanQueryToken(artist);

	std::wstring path = L"/api/get?track_name=" + UrlEncode(cleanTitle);
	if (!cleanArtist.empty())
	{
		path += L"&artist_name=" + UrlEncode(cleanArtist);
	}
	if (durationMs > 0)
	{
		path += std::format(L"&duration={}", durationMs / 1000);
	}

	std::string body = HttpGetRaw(L"lrclib.net", path, true, L"Accept: application/json\r\n");
	if (!body.empty())
	{
		rapidjson::Document doc;
		doc.Parse(body.c_str(), body.size());
		if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("syncedLyrics") && doc["syncedLyrics"].IsString())
		{
			LyricTrack parsed = ParseLrc(Utf8ToWide(doc["syncedLyrics"].GetString()));
			if (parsed.HasSynced)
			{
				return parsed;
			}
		}
	}

	const std::wstring q = cleanArtist.empty() ? cleanTitle : (cleanTitle + L" " + cleanArtist);
	const std::wstring searchPath = L"/api/search?q=" + UrlEncode(q);
	body = HttpGetRaw(L"lrclib.net", searchPath, true, L"Accept: application/json\r\n");
	if (body.empty())
	{
		return std::nullopt;
	}

	rapidjson::Document arr;
	arr.Parse(body.c_str(), body.size());
	if (arr.HasParseError() || !arr.IsArray())
	{
		return std::nullopt;
	}

	for (const auto &item : arr.GetArray())
	{
		if (item.IsObject() && item.HasMember("syncedLyrics") && item["syncedLyrics"].IsString())
		{
			LyricTrack parsed = ParseLrc(Utf8ToWide(item["syncedLyrics"].GetString()));
			if (parsed.HasSynced)
			{
				return parsed;
			}
		}
	}

	return std::nullopt;
}
