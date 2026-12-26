// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Whether a game program that this launcher started runs now, whatever it plays: a match, a
// practice, a watched game or a replay (each is a SubspaceNoGUI process of its own). Chat lines
// wait while one does, and no chat window comes forward.
bool GameProgramRuns();
