// SPDX-License-Identifier: MIT
// Copyright 2026 tyrannotorus, from Dead UI System: https://github.com/tyrannotorus/emulator-dead-ui-system
//
// The emulator as the host of a recomp module. The module plays the game in a process of its own; this
// process owns the menu, the module's options and the store, and sleeps while the game plays: it waits only on
// the pad and on a pipe the module holds, with no timer and no other thread.
//
// Two pipes, passed to the module as DEADUI_HOST=<read fd>,<write fd>. Lines of text:
//   to the module:   pause, resume, set <key> <value>, quit
//   from the module: ready (its first vblank), paused (nothing more of it reaches the screen)
// The module's pipe at its end: the module has ended. Its settings reach it at the start as --set key=value.
//
// Nothing here falls back on anything. A module that cannot run says why, on the screen and in the log, over
// this process's own menu, from which Core and the store can still be reached.
#pragma once
#include "recomp.h"
#include "ui.h"

#include <string>
#include <vector>

namespace deadui::host
{

// the module played until the player leaves it: what this process is to exit with. pages: the app's own rows in
// Options with the emulator picked (ui::Host::pages; a Controls page reads the pad itself while it is shown,
// ui::Screen::readsPad)
int run(recomp::Module module, const std::string& disc, std::vector<ui::Item> pages = {});

}
