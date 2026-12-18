// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Config/NetplaySettings.h"

namespace Config
{
static constexpr u16 DEFAULT_LISTEN_PORT = 2626;

// Configuration Information

// Main.NetPlay

const Info<std::string> NETPLAY_TRAVERSAL_SERVER{{System::Main, "NetPlay", "TraversalServer"},
                                                 "stun.dolphin-emu.org"};
const Info<u16> NETPLAY_TRAVERSAL_PORT{{System::Main, "NetPlay", "TraversalPort"}, 6262};
const Info<u16> NETPLAY_TRAVERSAL_PORT_ALT{{System::Main, "NetPlay", "TraversalPortAlt"}, 6226};
const Info<std::string> NETPLAY_TRAVERSAL_CHOICE{{System::Main, "NetPlay", "TraversalChoice"},
                                                 "traversal"};
const Info<std::string> NETPLAY_INDEX_URL{{System::Main, "NetPlay", "IndexServer"},
                                          "https://lobby.dolphin-emu.org"};

const Info<bool> NETPLAY_USE_INDEX{{System::Main, "NetPlay", "UseIndex"}, false};
const Info<std::string> NETPLAY_INDEX_NAME{{System::Main, "NetPlay", "IndexName"}, ""};
const Info<std::string> NETPLAY_INDEX_REGION{{System::Main, "NetPlay", "IndexRegion"}, ""};
const Info<std::string> NETPLAY_INDEX_PASSWORD{{System::Main, "NetPlay", "IndexPassword"}, ""};

const Info<std::string> NETPLAY_HOST_CODE{{System::Main, "NetPlay", "HostCode"}, "00000000"};

const Info<int> NETPLAY_SUBSPACE_PING_DISPLAY{{System::Main, "NetPlay", "SubspacePingDisplay"},
                                              0};
const Info<int> NETPLAY_SUBSPACE_HUD_NAMES{{System::Main, "NetPlay", "SubspaceHudNames"}, 3};
const Info<bool> NETPLAY_SUBSPACE_CORNER_SPRITE{{System::Main, "NetPlay", "SubspaceCornerSprite"},
                                                true};
const Info<bool> NETPLAY_SUBSPACE_CORNER_FPS{{System::Main, "NetPlay", "SubspaceCornerFps"}, true};
const Info<bool> NETPLAY_SUBSPACE_CORNER_PING{{System::Main, "NetPlay", "SubspaceCornerPing"},
                                              true};
const Info<bool> NETPLAY_SUBSPACE_STALL_RAISE{{System::Main, "NetPlay", "SubspaceStallRaise"},
                                              true};
const Info<bool> NETPLAY_SUBSPACE_DIRECT_LINKS{{System::Main, "NetPlay", "SubspaceDirectLinks"},
                                               true};
const Info<bool> NETPLAY_SUBSPACE_FRAME_MS{{System::Main, "NetPlay", "SubspaceFrameMs"}, false};
const Info<bool> NETPLAY_SUBSPACE_SHOW_HITBOXES{{System::Main, "NetPlay", "SubspaceShowHitboxes"},
                                                false};
const Info<bool> NETPLAY_SUBSPACE_SHOW_HURTBOXES{{System::Main, "NetPlay", "SubspaceShowHurtboxes"},
                                                 false};
const Info<bool> NETPLAY_SUBSPACE_SHOW_ECB{{System::Main, "NetPlay", "SubspaceShowEcb"}, false};
const Info<bool> NETPLAY_SUBSPACE_SHOW_HITBOX_ANGLES{
    {System::Main, "NetPlay", "SubspaceShowHitboxAngles"}, false};
const Info<int> NETPLAY_SUBSPACE_HITBOX_OPACITY{{System::Main, "NetPlay", "SubspaceHitboxOpacity"},
                                               40};
const Info<int> NETPLAY_SUBSPACE_HURTBOX_OPACITY{{System::Main, "NetPlay", "SubspaceHurtboxOpacity"},
                                                40};
const Info<int> NETPLAY_SUBSPACE_ECB_OPACITY{{System::Main, "NetPlay", "SubspaceEcbOpacity"}, 40};
const Info<std::string> NETPLAY_SUBSPACE_MATCH_SERVER{
    {System::Main, "NetPlay", "SubspaceMatchServer"}, "thebattleshiphalberd.com"};
const Info<int> NETPLAY_SUBSPACE_BUFFER{{System::Main, "NetPlay", "SubspaceBuffer"}, 2};
const Info<int> NETPLAY_SUBSPACE_ROLLBACK{{System::Main, "NetPlay", "SubspaceRollback"}, 7};
const Info<bool> NETPLAY_SUBSPACE_OVERRIDES{{System::Main, "NetPlay", "SubspaceOverrides"},
                                            false};
const Info<int> NETPLAY_SUBSPACE_AUTO_MODE{{System::Main, "NetPlay", "SubspaceAutoMode"}, 1};
const Info<bool> NETPLAY_SUBSPACE_MATCH_OVERRIDES{
    {System::Main, "NetPlay", "SubspaceMatchOverrides"}, false};
const Info<int> NETPLAY_SUBSPACE_MATCH_AUTO_MODE{{System::Main, "NetPlay", "SubspaceMatchAutoMode"},
                                                 1};
const Info<int> NETPLAY_SUBSPACE_MATCH_ROLLBACK{{System::Main, "NetPlay", "SubspaceMatchRollback"},
                                                7};
const Info<int> NETPLAY_SUBSPACE_MATCH_BUFFER{{System::Main, "NetPlay", "SubspaceMatchBuffer"}, 2};
const Info<int> NETPLAY_SUBSPACE_MATCH_PLAYERS{{System::Main, "NetPlay", "SubspaceMatchPlayers"},
                                               2};
const Info<std::string> NETPLAY_SUBSPACE_MATCH_NAME{{System::Main, "NetPlay", "SubspaceMatchName"},
                                                    ""};
const Info<int> NETPLAY_SUBSPACE_MAX_PING{{System::Main, "NetPlay", "SubspaceMaxPing"}, 120};
const Info<std::string> NETPLAY_SUBSPACE_RANKED_KEY{
    {System::Main, "NetPlay", "SubspaceRankedKey"}, ""};
const Info<int> NETPLAY_SUBSPACE_MATCH_MODE{{System::Main, "NetPlay", "SubspaceMatchMode"}, 0};

const Info<u16> NETPLAY_HOST_PORT{{System::Main, "NetPlay", "HostPort"}, DEFAULT_LISTEN_PORT};
const Info<std::string> NETPLAY_ADDRESS{{System::Main, "NetPlay", "Address"}, "127.0.0.1"};
const Info<u16> NETPLAY_CONNECT_PORT{{System::Main, "NetPlay", "ConnectPort"}, DEFAULT_LISTEN_PORT};
const Info<u16> NETPLAY_LISTEN_PORT{{System::Main, "NetPlay", "ListenPort"}, DEFAULT_LISTEN_PORT};

const Info<std::string> NETPLAY_NICKNAME{{System::Main, "NetPlay", "Nickname"}, "Player"};
const Info<bool> NETPLAY_USE_UPNP{{System::Main, "NetPlay", "UseUPNP"}, false};

const Info<bool> NETPLAY_ENABLE_QOS{{System::Main, "NetPlay", "EnableQoS"}, true};

const Info<bool> NETPLAY_ENABLE_CHUNKED_UPLOAD_LIMIT{
    {System::Main, "NetPlay", "EnableChunkedUploadLimit"}, false};
const Info<u32> NETPLAY_CHUNKED_UPLOAD_LIMIT{{System::Main, "NetPlay", "ChunkedUploadLimit"}, 3000};

const Info<u32> NETPLAY_BUFFER_SIZE{{System::Main, "NetPlay", "BufferSize"}, 1};
const Info<u32> NETPLAY_CLIENT_BUFFER_SIZE{{System::Main, "NetPlay", "BufferSizeClient"}, 1};

const Info<bool> NETPLAY_SAVEDATA_LOAD{{System::Main, "NetPlay", "SyncSaves"}, true};
const Info<bool> NETPLAY_SAVEDATA_WRITE{{System::Main, "NetPlay", "WriteSaveData"}, true};
const Info<bool> NETPLAY_SAVEDATA_SYNC_ALL_WII{{System::Main, "NetPlay", "SyncAllWiiSaves"}, false};
const Info<bool> NETPLAY_SYNC_CODES{{System::Main, "NetPlay", "SyncCodes"}, true};
const Info<bool> NETPLAY_RECORD_INPUTS{{System::Main, "NetPlay", "RecordInputs"}, false};
const Info<bool> NETPLAY_STRICT_SETTINGS_SYNC{{System::Main, "NetPlay", "StrictSettingsSync"},
                                              false};
const Info<std::string> NETPLAY_NETWORK_MODE{{System::Main, "NetPlay", "NetworkMode"},
                                             "fixeddelay"};
const Info<bool> NETPLAY_GOLF_MODE_OVERLAY{{System::Main, "NetPlay", "GolfModeOverlay"}, true};
const Info<bool> NETPLAY_HIDE_REMOTE_GBAS{{System::Main, "NetPlay", "HideRemoteGBAs"}, false};

}  // namespace Config
