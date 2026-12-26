// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core
{
class CPUThreadGuard;
}

namespace HLE_Misc
{
void UnimplementedFunction(const Core::CPUThreadGuard& guard);
void HBReload(const Core::CPUThreadGuard& guard);
void GeckoCodeHandlerICacheFlush(const Core::CPUThreadGuard& guard);
void GeckoReturnTrampoline(const Core::CPUThreadGuard& guard);
void OrcaFrameBoundary(const Core::CPUThreadGuard& guard);
void OrcaHitboxFrame(const Core::CPUThreadGuard& guard);
void OrcaFrameMark(const Core::CPUThreadGuard& guard);
void OrcaOneOffCopy(const Core::CPUThreadGuard& guard);
void OrcaPendingCopy(const Core::CPUThreadGuard& guard);
void OrcaLogicPhase(const Core::CPUThreadGuard& guard);
void OrcaShadowMark(const Core::CPUThreadGuard& guard);
void OrcaPadQueue(const Core::CPUThreadGuard& guard);
void OrcaDrawMark(const Core::CPUThreadGuard& guard);
void OrcaResimHide(const Core::CPUThreadGuard& guard);
void OrcaGameDraw(const Core::CPUThreadGuard& guard);
void OrcaTraceMark(const Core::CPUThreadGuard& guard);
void OrcaLoopTop(const Core::CPUThreadGuard& guard);
void OrcaPadPass(const Core::CPUThreadGuard& guard);
void OrcaLogicStep(const Core::CPUThreadGuard& guard);
void OrcaGameplayLoopTop(const Core::CPUThreadGuard& guard);
void OrcaPacingElapsed(const Core::CPUThreadGuard& guard);
void OrcaPacingSteps(const Core::CPUThreadGuard& guard);
void OrcaMemcpy(const Core::CPUThreadGuard& guard);
void OrcaFillMem(const Core::CPUThreadGuard& guard);
void OrcaModuleEvent(const Core::CPUThreadGuard& guard);
void OrcaHostMusic(const Core::CPUThreadGuard& guard);
void OrcaResultsPrompt(const Core::CPUThreadGuard& guard);
void OrcaResultsSaveKey(const Core::CPUThreadGuard& guard);
}  // namespace HLE_Misc
