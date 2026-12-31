#pragma once

#include "common/stringUtils.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace Libs::RosterDescription {

// NHL 27's keyboard takes 511 UTF-16 units. Its confirmation screen rejects
// even an en dash, or more than 250 characters, and then discards the whole draft.
// Give that screen a plain preview. The editor and ContentShare use the full text.
class Draft {
public:
	void Enable(bool enabled) { m_enabled = enabled; }

	bool Editing() const { return m_enabled && m_socket >= 0; }

	std::u16string Open(const std::u16string& initial) {
		std::scoped_lock lock(m_mutex);
		if (!m_preview.empty() && initial == m_preview) return m_text;
		// After 2181/7 the game keeps the preview in its list until the next
		// getFiles. Opening Edit again must not overwrite the saved ending.
		if (auto it = m_edited.find(initial); it != m_edited.end()) return it->second;
		return initial;
	}

	std::u16string Accept(std::u16string_view text) {
		std::scoped_lock lock(m_mutex);
		m_text.clear();
		m_preview.clear();
		for (char16_t c: text) {
			// A supplementary character ends the game's conversion on the next edit.
			if (c >= 0xdc00 && c <= 0xdfff) continue;
			if (c >= 0xd800 && c <= 0xdbff) c = u'?';
			if (c < 32 || (c >= 127 && c <= 160) || c == 0x2028 || c == 0x2029) c = u' ';
			m_text.push_back(c);
			if (c == u'&' || c == u'+' || c == u'%') {
				m_preview += c == u'&' ? u" and " : c == u'+' ? u" plus " : u" percent";
				continue;
			}
			if (c == u'–' || c == u'—' || c == u'−') c = u'-';
			if (c == u'’' || c == u'‘' || c == u'"' || c == u'“' || c == u'”') c = u'\'';
			if (c == u'/' || c == u'_') c = u'-';
			if (c == u'(' || c == u')') c = u' ';
			const bool latin = c >= 0xc0 && c <= 0x17f && c != u'×' && c != u'÷';
			if (!latin && !(c >= u'A' && c <= u'Z') && !(c >= u'a' && c <= u'z') && !(c >= u'0' && c <= u'9') &&
			    std::u16string_view(u" !',-.:;?").find(c) == std::u16string_view::npos) c = u'?';
			m_preview.push_back(c);
		}
		const auto first = m_preview.find_first_not_of(u' ');
		if (first == std::u16string::npos) {
			m_preview = m_text.find_first_not_of(u' ') == std::u16string::npos ? u"" : u"...";
		} else {
			m_preview.erase(m_preview.find_last_not_of(u' ') + 1);
			m_preview.erase(0, first);
		}
		// Keep both ends visible. Preview characters are one or two UTF-8 bytes.
		size_t bytes = 0;
		for (size_t i = 0; i < m_preview.size(); ++i) {
			bytes += m_preview[i] < 128 ? 1 : 2;
			if (bytes > 250) {
				m_preview = m_preview.substr(0, i - 42) + u"..." + m_preview.substr(m_preview.size() - 16);
				break;
			}
		}
		// Two cached list entries can have the same preview. Keep them distinct
		// without exceeding the form limit (121 two-byte characters plus suffix).
		const auto base = m_preview.substr(0, 121);
		for (unsigned n = 2; m_edited.contains(m_preview) && m_edited.at(m_preview) != m_text; ++n) {
			const auto suffix = std::to_string(n);
			m_preview = base + u" " + std::u16string(suffix.begin(), suffix.end());
		}
		return m_preview;
	}

	void Close(int socket) {
		if (m_socket != socket) return;
		std::scoped_lock lock(m_mutex);
		m_socket = -1;
		m_text.clear();
		m_preview.clear();
		m_pending.clear();
		m_edited.clear();
		m_retry = false;
	}

	// The game sends one FIRE2 request per write. Match the component, command,
	// leading Heat2 DESC field and exact preview. Leave every other write alone.
	template <typename Sender>
	int64_t Send(int socket, std::string_view frame, Sender send) {
		if (!m_enabled) return send(frame);
		if (!frame.empty() && socket == m_socket && m_retry) {
			std::scoped_lock lock(m_mutex);
			if (!m_pending.empty()) return SendPending(1, send);
		}
		const auto* b = reinterpret_cast<const uint8_t*>(frame.data());
		if (frame.size() < 16 || frame.size() > 8192 || b[6] != 0x08 || b[7] != 0x85 || b[8] != 0 ||
		    (b[13] >> 5) != 0 || b[0] || b[1] || 16u + (b[4] * 256u + b[5]) + (b[2] * 256u + b[3]) != frame.size()) {
			return send(frame);
		}
		const size_t pos = 16 + b[4] * 256 + b[5];
		if (b[9] == 2) {
			// Share Your Files asks for one creator (FOID, list of one struct).
			const bool creator = frame.substr(pos).find("\x9a\xfa\x64\x04\x03\x01") != std::string_view::npos;
			std::scoped_lock lock(m_mutex);
			m_socket = creator ? socket : -1;
			m_edited.clear();
			m_text.clear();
			m_preview.clear();
			return send(frame);
		}
		if (socket != m_socket || (b[9] != 4 && b[9] != 7)) return send(frame);
		std::scoped_lock lock(m_mutex);
		if (m_preview.empty() || m_preview == m_text) return send(frame);
		const auto preview = Field(Common::Utf16ToUtf8(m_preview));
		if (frame.substr(pos, preview.size()) != preview) return send(frame);
		m_pending = frame;
		m_pending.replace(pos, preview.size(), Field(Common::Utf16ToUtf8(m_text)));
		const auto size = m_pending.size() - pos;
		m_pending[2] = static_cast<char>(size >> 8);
		m_pending[3] = static_cast<char>(size);
		if (b[9] == 7) {
			if (m_edited.size() >= 100) m_edited.erase(m_edited.begin());
			m_edited[m_preview] = m_text;
		}
		return SendPending(frame.size(), send);
	}

private:
	static std::string Field(const std::string& value) {
		std::string result("\x92\x5c\xe3\x01"); // DESC, string
		const size_t length = value.size() + 1;
		result += static_cast<char>((length & 63) | (length >= 64 ? 128 : 0));
		if (length >= 64) result += static_cast<char>(length >> 6);
		result += value;
		result += '\0';
		return result;
	}

	template <typename Sender>
	int64_t SendPending(size_t original, Sender send) {
		while (!m_pending.empty()) {
			const auto sent = send(m_pending);
			if (sent <= 0) {
				if (!m_retry) m_pending.clear(); // guest will retry the original frame
				return sent;
			}
			m_pending.erase(0, sent);
			// Hold one guest byte until the expanded frame has been written.
			if (!m_pending.empty() && !m_retry) {
				m_retry = true;
				return static_cast<int64_t>(original) - 1;
			}
		}
		m_retry = false;
		m_preview.clear();
		m_text.clear();
		return static_cast<int64_t>(original);
	}

	std::atomic<bool> m_enabled {false};
	std::atomic<int>  m_socket {-1};
	std::atomic<bool> m_retry {false};
	std::mutex        m_mutex;
	std::u16string    m_text, m_preview;
	std::map<std::u16string, std::u16string> m_edited;
	std::string       m_pending;
};

inline Draft draft;

} // namespace Libs::RosterDescription
