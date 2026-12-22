/* The emulator thread of the Windows player: pacing, sound, microphone. The window only queues events and reads copies. */
#pragma once
#include <windows.h>
#include <string>
extern "C" {
#include "u5session.h"
}

struct Info { int state = U5S_BOOTING, speed = 0; bool loaded = false; u5track track = {}; char note[96] = ""; };

bool player_start(const std::string &firmware, const std::string &state, const std::string &music, int start_volume, bool resume, bool log);
void player_stop();                                     /* saves; returns when everything is written */
void player_button(int button, bool down);
void player_cycle();
void player_start_volume(int v);
bool player_screen(uint8_t pix[128 * 64], uint32_t *serial);         /* true if the picture is a new one */
void player_status(Info *s);
