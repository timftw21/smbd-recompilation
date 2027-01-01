#pragma once
#include <cstdint>

namespace smbd {
// Native thread records are cleared before publication. This host registers no
// optional callback record; original accesses to that word are audited separately.
struct NativeThreadAbi {
    static constexpr std::uint32_t current=0x20, tls_current=0x28;
    static constexpr std::uint32_t priority=0x32,base_priority=0x70,disable_boost=0x73,suspend_count=0x75;
    static constexpr std::uint32_t terminated=0x77,exit_status=0x120,unique_thread=0x12C;
    static constexpr std::uint32_t tib=0x400, optional_callbacks=0x250;
};
}
