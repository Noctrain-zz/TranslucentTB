#pragma once
#include "arch.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct LyricLine {
	int64_t TimeMs = 0;
	std::wstring Text;
};

struct LyricTrack {
	std::vector<LyricLine> Lines;
	bool HasSynced = false;
};

struct LyricFetchResult {
	LyricTrack Lyrics;
	int64_t DurationMs = 0;
	std::vector<uint8_t> CoverBytes;
};

struct ActiveLyricInfo {
	std::wstring Text;
	size_t Index = static_cast<size_t>(-1);
	int64_t StartMs = 0;
	int64_t EndMs = 0;
};

class LyricsProvider final {
public:
	using Callback = std::function<void(uint64_t generation, LyricFetchResult result)>;

	LyricsProvider();
	~LyricsProvider();

	LyricsProvider(const LyricsProvider &) = delete;
	LyricsProvider &operator=(const LyricsProvider &) = delete;

	// Requests lyrics (and optionally cover art) asynchronously. Calls callback on a background thread if generation is still current.
	uint64_t RequestLyrics(std::wstring title, std::wstring artist, int64_t durationMs, bool needCover, Callback callback, int64_t neteaseSongId = 0);
	void CancelPending() noexcept;

	static LyricTrack ParseLrc(const std::wstring &lrcText);
	static std::wstring GetActiveLine(const LyricTrack &track, int64_t positionMs, size_t *outIndex = nullptr);
	static ActiveLyricInfo GetActiveLineInfo(const LyricTrack &track, int64_t positionMs, int64_t offsetMs = 0);

private:
	static std::string HttpGetRaw(const std::wstring &host, const std::wstring &path, bool useHttps, const std::wstring &extraHeaders = L"");
	static std::vector<uint8_t> HttpGetUrlBytes(const std::wstring &url);
	static std::wstring Utf8ToWide(const std::string &utf8);
	static std::string WideToUtf8(const std::wstring &wide);
	static std::wstring UrlEncode(const std::wstring &text);
	static std::wstring CleanQueryToken(const std::wstring &text);

	static std::optional<LyricFetchResult> FetchFromNetEaseById(int64_t songId, int64_t durationMs, bool needCover);
	static std::optional<LyricFetchResult> FetchFromNetEase(const std::wstring &title, const std::wstring &artist, int64_t durationMs, bool needCover);
	static std::optional<LyricTrack> FetchFromLrcLib(const std::wstring &title, const std::wstring &artist, int64_t durationMs);

	struct SharedState {
		std::atomic<uint64_t> Generation { 0 };
		std::atomic<bool> Destroyed { false };
		std::mutex CacheMutex;
		std::unordered_map<std::wstring, LyricFetchResult> Cache;
	};

	std::shared_ptr<SharedState> m_State;
};
