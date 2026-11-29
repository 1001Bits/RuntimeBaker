// Faster Objects FO4: the engine's own scaled collision, for iScaledCollision=1. The same engine path the census' havokscale tool
// runs (tools/census/src/HavokScale.cpp, Ghidra OG 1.10.163): load a bhkPhysicsSystem from the packfile, clone it with the scale
// (CopyMembers -> ScaleSystem -> ScaleShape; a SCOL part of a scaled ref: part scale, then a second clone with the ref scale), save
// the clone. Byte equal to the CK on 716 of 716 (lab run hs-01, about 1.2 ms per entry). The main thread at the safe point only, and
// PipelineHost only asks at the main menu. Every engine address comes from the per-runtime table (core/Addresses.cpp, the Scaled* and
// Cloning* rows, ScaledCollisionRows); a runtime where one of them is not established or differs keeps the baker's counted unscaled copy.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "pipeline/Pipeline.h"

namespace fobj::scaled_engine {

// Every row of the path verified against the running game (engine::Init) and bhkStream's layout the verified one. Asked once, any thread.
bool Available() noexcept;
// Main thread, at the safe point. An access violation inside the engine ends production for the session.
pipeline::ScaledResult Produce(const pipeline::ScaledRequest& request) noexcept;

}  // namespace fobj::scaled_engine
