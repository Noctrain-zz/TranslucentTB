#pragma once
#include <algorithm>
#include <string_view>

#include "rapidjsonhelper.hpp"

struct MusicWidgetConfig {
	bool Enabled = true;
	bool ShowLyrics = true;
	bool HideOnFullscreen = true;
	bool HideWhenIdle = true;
	int IdleTimeoutSeconds = 8;
	int Width = 380;
	int LeftMargin = 12;
	int LyricsOffsetMs = 0;

	template<class Writer>
	inline void Serialize(Writer &writer) const
	{
		rjh::Serialize(writer, Enabled, ENABLED_KEY);
		rjh::Serialize(writer, ShowLyrics, SHOW_LYRICS_KEY);
		rjh::Serialize(writer, HideOnFullscreen, HIDE_ON_FULLSCREEN_KEY);
		rjh::Serialize(writer, HideWhenIdle, HIDE_WHEN_IDLE_KEY);

		rjh::WriteKey(writer, IDLE_TIMEOUT_KEY);
		writer.Int(IdleTimeoutSeconds);

		rjh::WriteKey(writer, WIDTH_KEY);
		writer.Int(Width);

		rjh::WriteKey(writer, LEFT_MARGIN_KEY);
		writer.Int(LeftMargin);

		rjh::WriteKey(writer, LYRICS_OFFSET_MS_KEY);
		writer.Int(LyricsOffsetMs);
	}

	inline void Deserialize(const rjh::value_t &obj, void (*unknownKeyCallback)(std::wstring_view) = nullptr)
	{
		rjh::EnsureType(rj::Type::kObjectType, obj.GetType(), L"music_widget");

		for (auto it = obj.MemberBegin(); it != obj.MemberEnd(); ++it)
		{
			rjh::EnsureType(rj::Type::kStringType, it->name.GetType(), L"member name");
			const auto key = rjh::ValueToStringView(it->name);

			if (key == ENABLED_KEY)
			{
				rjh::Deserialize(it->value, Enabled, key);
			}
			else if (key == SHOW_LYRICS_KEY)
			{
				rjh::Deserialize(it->value, ShowLyrics, key);
			}
			else if (key == HIDE_ON_FULLSCREEN_KEY)
			{
				rjh::Deserialize(it->value, HideOnFullscreen, key);
			}
			else if (key == HIDE_WHEN_IDLE_KEY)
			{
				rjh::Deserialize(it->value, HideWhenIdle, key);
			}
			else if (key == IDLE_TIMEOUT_KEY)
			{
				rjh::EnsureType(rj::Type::kNumberType, it->value.GetType(), key);
				IdleTimeoutSeconds = std::clamp(it->value.GetInt(), 0, 600);
			}
			else if (key == WIDTH_KEY)
			{
				rjh::EnsureType(rj::Type::kNumberType, it->value.GetType(), key);
				Width = std::clamp(it->value.GetInt(), 200, 680);
			}
			else if (key == LEFT_MARGIN_KEY)
			{
				rjh::EnsureType(rj::Type::kNumberType, it->value.GetType(), key);
				LeftMargin = std::clamp(it->value.GetInt(), 0, 200);
			}
			else if (key == LYRICS_OFFSET_MS_KEY)
			{
				rjh::EnsureType(rj::Type::kNumberType, it->value.GetType(), key);
				LyricsOffsetMs = std::clamp(it->value.GetInt(), -30000, 30000);
			}
			else if (unknownKeyCallback)
			{
				unknownKeyCallback(key);
			}
		}
	}

private:
	static constexpr std::wstring_view ENABLED_KEY = L"enabled";
	static constexpr std::wstring_view SHOW_LYRICS_KEY = L"show_lyrics";
	static constexpr std::wstring_view HIDE_ON_FULLSCREEN_KEY = L"hide_on_fullscreen";
	static constexpr std::wstring_view HIDE_WHEN_IDLE_KEY = L"hide_when_idle";
	static constexpr std::wstring_view IDLE_TIMEOUT_KEY = L"idle_timeout_seconds";
	static constexpr std::wstring_view WIDTH_KEY = L"width";
	static constexpr std::wstring_view LEFT_MARGIN_KEY = L"left_margin";
	static constexpr std::wstring_view LYRICS_OFFSET_MS_KEY = L"lyrics_offset_ms";
};
