#ifndef KYTY_LIBS_CROSSCREASE_SOCIAL_H_
#define KYTY_LIBS_CROSSCREASE_SOCIAL_H_

// CrossCrease friends panel (NHL 27 PPSA34063, online play through a CrossCrease server).
//
// A slim panel drawn over the game by the system overlay: friends with what they are doing (online,
// in an Online Versus lobby, searching, in a match, in World of CHEL), friend requests and player
// search, private chat, the current match or CHEL party chat, and Online Versus challenges. NHL 27
// cannot invite a chosen player into an Online Versus match, so a challenge asks the server to pair
// the two friends only with each other once both search Online Versus in the same mode.
//
// F3 opens and closes the panel; while it is open the mouse and keyboard go to the panel, never to
// the game, and Esc goes back or closes it. New messages, friend requests and challenges show as
// small notices in the top right corner; their buttons can be clicked while the panel is closed.
//
// Requests go through the CrossCrease HTTP gateway (POST update.layer.ea.com/crosscrease/social/v2)
// and are signed with the player's CrossCrease sign-in secret, which itself never leaves the PC.
// Does nothing offline, for other games, or when the gateway is not configured.

#include <cstdint>

union SDL_Event;
struct SDL_Window;
struct ImGuiIO;

namespace Libs::CrossCreaseSocial {

// Called once after the main executable is loaded (eboot_base: its load address).
void Start(uint64_t eboot_base);

// Event thread. True when the event was used by the panel (the game must not see it).
bool ProcessInput(SDL_Window* window, const SDL_Event& event);
// Event thread, once per loop: applies mouse and text-input capture changes made while drawing.
void Tick(SDL_Window* window);
// True while the panel has the mouse and keyboard.
bool Capturing();

// Render thread (system overlay).
// While the overlay's font atlas is being set up: adds the panel's own font (Segoe UI or a close
// system font); the panel uses ImGui's default font when none is installed.
void     AddFonts(ImGuiIO& io);
bool     Visible();
uint64_t Revision();
// Before ImGui::NewFrame: hands queued mouse and keyboard input to ImGui.
void FeedInput();
// Between ImGui::NewFrame and ImGui::Render; top: where free screen space starts (below other overlays).
void Draw(float width, float height, float top);

} // namespace Libs::CrossCreaseSocial

#endif /* KYTY_LIBS_CROSSCREASE_SOCIAL_H_ */
