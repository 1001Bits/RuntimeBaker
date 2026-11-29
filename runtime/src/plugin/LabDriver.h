// Faster Objects FO4: the lab driver's game side (the mailbox is core/Mailbox.h). LAB ONLY: when the bench probe refuses a runtime (VR
// 1.2.72), this answers its mailbox so the harness drives the game unchanged. Active only with DTL_BENCH_DIR set, [Lab] bLabDriver=1 and no
// other driver answering; never in a player's setup. Console lines go through the engine's own Console::ExecuteCommand, on the main
// thread at the safe point; the state the harness reads comes from the player singleton and the load phases.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Settings.h"

namespace fobj::lab_driver {

// Plugin load: the folder and the sequence commands.cmd holds already (an earlier run's batch never runs). Nothing without DTL_BENCH_DIR
// or with bLabDriver=0.
void Configure(const Settings& settings) noexcept;
// kGameDataReady: when no other driver answers the mailbox, writes ready.json and starts the watcher thread.
void OnDataReady() noexcept;
// The safe point (main thread): runs a waiting batch; the watcher writes its ack.
void OnFrame() noexcept;

}  // namespace fobj::lab_driver
