// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <vector>

#include "Common/CommonTypes.h"
#include "VideoCommon/TextureDecoder.h"

class PointerWrap;

struct RollbackVideoCapture
{
  static constexpr int NONE = 0;
  static constexpr int PENDING = 1;
  static constexpr int READY = 2;
  std::atomic<int> state{NONE};
  std::vector<u8> data;
  RollbackTmemSnapshot tmem;
};

void VideoCommon_DoState(PointerWrap& p);
bool VideoCommon_UsesQueuedCapture();
void VideoCommon_SetSaveCapture(std::shared_ptr<RollbackVideoCapture> capture);
void VideoCommon_SetLoadCapture(std::shared_ptr<RollbackVideoCapture> capture);
bool VideoCommon_DoStateQueued(PointerWrap& p);
void VideoCommon_SyncGpu();
void VideoCommon_DrawRestOfFrame();
void VideoCommon_SetRollbackTmem(RollbackTmemSnapshot* snapshot);

void VideoCommon_SetSkipRender(bool skip);
bool VideoCommon_IsSkippingRender();
void VideoCommon_RequestSkipRender(bool skip);
void VideoCommon_ResumeAtNextFrame();
void VideoCommon_NoteMainThreadCommandTime(u64 nanoseconds);
void VideoCommon_TakeMainThreadCommandTime(u64* skipping_ns, u64* drawing_ns);
void VideoCommon_ResetSkipForLoad();
void VideoCommon_DrainForLoad();
void VideoCommon_SyncForSave();
void VideoCommon_NoteDecodedBytes(u32 bytes);
void VideoCommon_OnXfbCopy();
bool VideoCommon_FrameEndPresentActive();
bool VideoCommon_PresentAtXfbCopy();
void VideoCommon_NoteXfbCopyDone();
bool VideoCommon_IsFrameEndToken(u16 token);
bool VideoCommon_TakeFrameEndPresent();
void VideoCommon_OnGuestDraw();

void VideoCommon_SetPresentSuppressed(bool suppressed);
bool VideoCommon_IsPresentSuppressed();

void VideoCommon_SetRollbackSnapshot(bool snapshot);
bool VideoCommon_IsRollbackSnapshot();

void VideoCommon_SetSnapshotRedisplays(bool redisplays);
bool VideoCommon_LoadRedisplays();
