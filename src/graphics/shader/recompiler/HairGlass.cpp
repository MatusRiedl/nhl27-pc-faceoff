#include "graphics/shader/recompiler/HairGlass.h"

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace Libs::Graphics::ShaderRecompiler {

namespace {

std::atomic<bool>                           g_has_test_roles {false};
std::shared_mutex                           g_test_roles_mutex;
std::unordered_map<uint64_t, HairGlassRole> g_test_roles;

bool HairGlassEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_HAIR_GLASS");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

} // namespace

HairGlassRole HairGlassRoleOf(uint64_t pixel_shader_hash) {
	if (g_has_test_roles.load(std::memory_order_acquire)) {
		std::shared_lock lock(g_test_roles_mutex);
		if (const auto found = g_test_roles.find(pixel_shader_hash); found != g_test_roles.end()) {
			return found->second;
		}
	}
	if (!HairGlassEnabled()) {
		return HairGlassRole::None;
	}
	switch (pixel_shader_hash) {
		// Rink glass: the panes (dual source: D = H + D * T) and what is printed on them (premultiplied).
		case 0x33037c605e42f4ceull:
		case 0x0b3d49bfb81e2919ull: return HairGlassRole::Glass;
		// Soft edges of hair cards (hair, beard, brows), blended after the solid hair wrote its depth.
		case 0x2a217215c711d52dull:
		case 0x2b39f281effff2c7ull:
		case 0x56dfa92467c8711bull:
		case 0x90706b3b8807c997ull:
		case 0x2bc80ef8e7ea5ff1ull:
		case 0x136eed67e0cb25f8ull:
		case 0x9eaaf80c6d8ef848ull: return HairGlassRole::Hair;
		default: return HairGlassRole::None;
	}
}

void SetHairGlassRoleForTest(uint64_t pixel_shader_hash, HairGlassRole role) {
	std::unique_lock lock(g_test_roles_mutex);
	g_test_roles[pixel_shader_hash] = role;
	g_has_test_roles.store(true, std::memory_order_release);
}

} // namespace Libs::Graphics::ShaderRecompiler
