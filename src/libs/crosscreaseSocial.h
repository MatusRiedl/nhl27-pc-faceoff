#ifndef KYTY_LIBS_CROSSCREASE_SOCIAL_H_
#define KYTY_LIBS_CROSSCREASE_SOCIAL_H_

// CrossCrease friends panel for NHL 27 (PPSA34063, online play through a CrossCrease server).
//
// The panel itself is CrossCreaseNet (3rdparty/crosscreasenet, https://github.com/CrossCrease/CrossCreaseNet):
// one friends panel with the same look and features in every CrossCrease game (NHL 17, NHL 20,
// NHL 27). Friends show the game they are running, their name there and where they are (for
// NHL 27: Online Versus, World of CHEL, or an online match with the score); friend requests and
// player search, private chat, the current match or CHEL party chat, and Online Versus challenges.
// NHL 27 cannot invite a chosen player into an Online Versus match, so a challenge asks the server
// to pair the two friends only with each other once both search Online Versus in the same mode.
//
// F3 opens and closes the panel; while it is open the mouse and keyboard go to the panel, never to
// the game, and Esc goes back or closes it. New messages, friend requests and challenges show as
// small notices in the top right corner; their buttons can be clicked while the panel is closed.
//
// This file is the NHL 27 part (crosscreaseSocial.cpp): requests go through the CrossCrease HTTP
// gateway (POST update.layer.ea.com/crosscrease/social/v2), signed with the player's CrossCrease
// sign-in secret, which itself never leaves the PC. When the CrossCrease launcher started Faceoff
// with a CrossCrease ID ticket (CROSSCREASE_ID_TICKET), the account is linked to that ID first, so
// the server shows the player's friends from every CrossCrease game. After an accepted challenge
// Faceoff walks the player to Online Versus team selection. Does nothing offline, for other games,
// or when the gateway is not configured.

#include <crosscrease/friends_panel.h>

#include <cstdint>

namespace Libs::CrossCreaseSocial {

namespace Panel = CrossCrease::FriendsPanel;

// Called once after the main executable is loaded (eboot_base: its load address).
void Start(uint64_t eboot_base);

// Event thread. True when the event was used by the panel (the game must not see it).
inline bool ProcessInput(SDL_Window* window, const SDL_Event& event) { return Panel::ProcessInput(window, event); }
// Event thread, once per loop: applies mouse and text-input capture changes made while drawing.
inline void Tick(SDL_Window* window) { Panel::Tick(window); }
// True while the panel has the mouse and keyboard.
inline bool Capturing() { return Panel::Capturing(); }

// Render thread (system overlay).
inline void     AddFonts(ImGuiIO& io) { Panel::AddFonts(io); }
inline bool     Visible() { return Panel::Visible(); }
inline uint64_t Revision() { return Panel::Revision(); }
// Before ImGui::NewFrame: hands queued mouse and keyboard input to ImGui.
inline void FeedInput() { Panel::FeedInput(); }
// Between ImGui::NewFrame and ImGui::Render; top: where free screen space starts (below other overlays).
inline void Draw(float width, float height, float top) { Panel::Draw(width, height, top); }

} // namespace Libs::CrossCreaseSocial

#endif /* KYTY_LIBS_CROSSCREASE_SOCIAL_H_ */
