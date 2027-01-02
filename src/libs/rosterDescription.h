#pragma once

#include "common/stringUtils.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace Libs::RosterDescription {

inline constexpr uint32_t MaxLength = 1024;

// NHL 27's keyboard takes 511 UTF-16 units. Its confirmation screen rejects
// even an en dash, or more than 250 characters, and then discards the whole draft.
// Give that screen a plain preview. The editor and ContentShare use the full text.
class Draft {
public:
	struct Entry {
		std::string preview, name;
		std::u16string text;
	};

	// Only watch the current getFiles reply. TCP may split its header or body
	// at any byte. Match the request number and keep guest bytes unchanged.
	void Receive(int socket, std::string_view bytes) {
		if (socket < 0 || socket != m_waiting) return;
		std::scoped_lock lock(m_mutex);
		if (socket != m_waiting) return;
		constexpr size_t limit = 512 * 1024;
		m_reply.append(bytes.substr(0, limit));
		while (m_reply.size() >= 16) {
			const auto* b = reinterpret_cast<const uint8_t*>(m_reply.data());
			if (b[0] || b[1] >= 8) break;
			const size_t size = 16u + (b[4] * 256u + b[5]) + (b[1] << 16) + b[2] * 256u + b[3];
			if (size > limit) break;
			if (size > m_reply.size()) return;
			if (b[6] == 8 && b[7] == 0x85 && !b[8] && b[9] == 2 && m_reply.compare(10, 3, m_message) == 0) {
				ReadPage(std::string_view(m_reply).substr(0, size));
				m_has_page = !m_page.empty();
				break;
			}
			m_reply.erase(0, size);
		}
		if (m_reply.size() < 16) return;
		m_waiting = -1;
		m_reply.clear();
	}

	bool HasPage() const { return m_has_page && !m_options; }

	void Options() {
		if (m_has_page && !m_visible) m_options = true;
	}

	void Back() {
		if (!m_options.exchange(false)) LeaveList();
	}

	// The roster menu sends no network request when Back returns to the hub.
	void LeaveList() {
		m_has_page = false;
		m_options = false;
		m_visible = false;
	}

	bool Visible() const { return m_visible; }

	bool Navigate(int step, bool toggle) {
		std::scoped_lock lock(m_mutex);
		if (!HasPage() || m_page.empty()) return false;
		if (toggle) m_visible = !m_visible;
		if (m_visible) m_index = (m_index + m_page.size() + step) % m_page.size();
		return true;
	}

	bool Current(Entry& entry, size_t& index, size_t& count) {
		std::scoped_lock lock(m_mutex);
		if (!m_visible || m_page.empty()) return false;
		index = m_index;
		count = m_page.size();
		entry = m_page[index];
		return true;
	}

	void Enable(bool enabled) { m_enabled = enabled; }

	bool Editing() const { return m_enabled && m_socket >= 0; }

	std::u16string Open(const std::u16string& initial) {
		std::scoped_lock lock(m_mutex);
		if (!m_preview.empty() && initial == m_preview) return m_text;
		// After 2181/7 the game keeps the preview in its list until the next
		// getFiles. Opening Edit again must not overwrite the saved ending.
		if (auto it = m_edited.find(initial); it != m_edited.end()) return it->second;
		m_open.clear();
		if (!m_page.empty()) {
			const auto key = Common::Utf16ToUtf8(initial);
			for (const auto& entry : m_page) {
				if (entry.preview == key) {
					m_open = key;
					return entry.text;
				}
			}
		}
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
		if (m_socket != socket && m_page_socket != socket) return;
		std::scoped_lock lock(m_mutex);
		m_waiting = m_page_socket = -1;
		LeaveList();
		m_page.clear();
		m_reply.clear();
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
			LeaveList();
			m_page.clear();
			m_open.clear();
			m_index = 0;
			m_reply.clear();
			m_message = frame.substr(10, 3);
			m_waiting = m_page_socket = socket;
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
			for (auto& entry : m_page) {
				if (entry.preview == m_open) entry.text = m_text;
			}
			if (m_edited.size() >= 100) m_edited.erase(m_edited.begin());
			m_edited[m_preview] = m_text;
		}
		return SendPending(frame.size(), send);
	}

private:
	// XTXT is the last Heat2 string in the reply. The server strips tabs
	// and newlines from user fields before joining columns and rows.
	void ReadPage(std::string_view frame) {
		auto pos = frame.find("\xe3\x4e\x34\x01");
		if (pos == frame.npos || frame.back() != '\0') return;
		pos += 4;
		size_t length = 0;
		for (unsigned shift : {0u, 6u, 13u}) {
			if (pos == frame.size()) return;
			const uint8_t byte = frame[pos++];
			length |= size_t(byte & (shift ? 127 : 63)) << shift;
			if (!(byte & 128)) break;
		}
		if (!length || length != frame.size() - pos) return;
		auto rows = frame.substr(pos, length - 1);
		// With error texts it does not throw: Linux and macOS build without exceptions.
		std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t> convert(std::string {}, std::u16string {});
		while (!rows.empty() && m_page.size() < 100) {
			const auto row = rows.substr(0, rows.find('\n'));
			const auto a = row.find('\t'), b = row.rfind('\t');
			if (!a || a == b || row.size() > 4096) return;
			const auto raw = row.substr(b + 1);
			auto text = convert.from_bytes(raw.data(), raw.data() + raw.size());
			if (text.empty() != raw.empty() || text.size() > MaxLength || convert.converted() != raw.size()) return;
			m_page.push_back({std::string(row.substr(0, a)), std::string(row.substr(a + 1, b - a - 1)), std::move(text)});
			if (row.size() == rows.size()) break;
			rows.remove_prefix(row.size() + 1);
		}
	}

	std::atomic<int> m_waiting {-1}, m_page_socket {-1};
	std::atomic<bool> m_visible {false}, m_has_page {false}, m_options {false};
	std::string m_reply, m_message, m_open;
	std::vector<Entry> m_page;
	size_t m_index = 0;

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
