#pragma once

#include <string_view>
#include <thread>

namespace CrossCrease {
// Keep the returned worker alive only while the guest is running.
[[nodiscard]] std::jthread StartDiscord(std::string_view title_id) noexcept;
}
