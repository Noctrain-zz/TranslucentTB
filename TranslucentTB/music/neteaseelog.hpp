#pragma once
#include "arch.h"
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <windef.h>

struct NetEaseElogState {
	bool Valid = false;
	bool IsPlaying = false;
	int64_t SongId = 0;
	int64_t DurationMs = 0;
	int64_t BasePositionMs = 0;
	uint64_t BaseTickMs = 0;
};

// Non-invasive reader for NetEase Cloud Music 3.x local playback log (%LOCALAPPDATA%\NetEase\CloudMusic\cloudmusic.elog).
// Recovers exact songId, play/pause state, and millisecond playback position across mid-song startup and timeline seeks.
class NetEaseElogTracker final {
public:
	NetEaseElogTracker();

	// Incrementally polls newly appended bytes for the given cloudmusic.exe main PID.
	// Returns true if the tracker has valid state for this PID.
	bool Poll(DWORD targetPid);

	void Reset() noexcept;
	const NetEaseElogState &State() const noexcept { return m_State; }
	int64_t GetCurrentPositionMs() const noexcept;

private:
	void ProcessLine(std::string_view line, DWORD targetPid, uint64_t nowTickMs);
	static bool ParseHeader(std::string_view line, DWORD &outPid, uint64_t &outTickMs) noexcept;
	static int64_t ParseSongIdField(std::string_view text, std::string_view key) noexcept;
	static int64_t ParseInt64Field(std::string_view text, std::string_view key) noexcept;

	std::array<uint8_t, 256> m_DecodeTable {};
	std::wstring m_ElogPath;

	DWORD m_TrackedPid = 0;
	uint64_t m_LastFileOffset = 0;
	bool m_Initialized = false;
	std::string m_PartialLine;

	std::unordered_map<int64_t, int64_t> m_SongDurations;
	NetEaseElogState m_State;
};
