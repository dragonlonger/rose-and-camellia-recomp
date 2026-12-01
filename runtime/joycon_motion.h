#pragma once

#include <SDL3/SDL.h>

// Called by the input event thread when Player 1 changes controllers.
void joycon_motion_select(SDL_Gamepad *gamepad);
void joycon_motion_event(const SDL_GamepadSensorEvent *event);
bool joycon_motion_active(void);

// Opt-in SDL virtual Joy-Con pair for end-to-end input testing.
void joycon_motion_fixture_open(void);
void joycon_motion_fixture_frame(uint64_t frame, bool guarding);
bool joycon_motion_fixture_event(const SDL_Event *event);
