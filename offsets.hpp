// Offsets for game build 10955 (Steam AppId 730), dumped with a2x/cs2-dumper
// (linux branch) and verified against the running process. They go stale with
// every game update; the README explains how to re-dump them.
#pragma once
#include <cstdint>

namespace off {

// module-relative globals (libclient.so)
inline constexpr uintptr_t entity_list             = 73975800; // dwEntityList
inline constexpr uintptr_t local_player_controller = 76355256; // dwLocalPlayerController
inline constexpr uintptr_t view_matrix             = 76615616; // dwViewMatrix, 16 floats

// CEntityList: chunk pointer array at +0x10, 512 identities per chunk,
// 0x70 bytes each, and the qword at the identity start is the C_BaseEntity*.
inline constexpr uintptr_t chunk_array  = 0x10;
inline constexpr uintptr_t chunk_stride = 0x70;
inline constexpr int       chunk_size   = 512;   // slots per chunk
inline constexpr int       max_index    = 2047;  // 4 chunks is plenty

// schema field offsets
inline constexpr uintptr_t m_iHealth        = 1212;
inline constexpr uintptr_t m_iTeamNum       = 1367;
inline constexpr uintptr_t m_pGameSceneNode = 1184;
inline constexpr uintptr_t m_vecAbsOrigin   = 200; // inside CGameSceneNode

} // namespace off
