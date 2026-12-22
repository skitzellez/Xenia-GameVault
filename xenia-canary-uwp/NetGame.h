// Copyright (c) 2026 Skitzelles - part of Xenia for Game Vault (github.com/skitzellez/xbox-game-vault).
// Licensed like the rest of Xenia (BSD, see LICENSE in the root).
#pragma once

#include <string>

namespace NetGame {

// Game Vault sends "smb://<server>/<share>/<path in the share>" as the game and netcred=<file>: a file in the
// folder only Game Vault and its emulators can open, one line per share "server<tab>share<tab>user<tab>password".
// The file is read once, written over and deleted. The game is then read over the network (libsmb2, smb2.dll)
// and registered with xe::filesystem under the stand-in path returned here; "" when it cannot be opened.
std::string Open(const std::string& url, const std::string& cred_file);

// Xenia starts itself again when the console takes the graphics device away before the first picture (App.cpp). The
// sign-in is kept for that, encrypted for this app (DPAPI), until ForgetSignIns. KeepSignInsForNextStart puts it,
// still encrypted, where the next start reads it once and deletes it; false: it could not.
bool KeepSignInsForNextStart();
void ForgetSignIns(bool delete_kept = false);

}  // namespace NetGame
