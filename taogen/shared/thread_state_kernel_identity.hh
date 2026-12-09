#pragma once
#include <cstdint>
#include <optional>
#include <string_view>

namespace fastsim {
// Keep the exact ELF identities in sync with the scheduler-profile preflight.
// The original Linux 5.4.49 ELF and its software-prefetch-disabled variant
// have the same audited scheduler ABI.
inline bool audited_linux54_scheduler_kernel(std::string_view sha256)
{
    return sha256 ==
        "da3d5e7dbf696b977f635d1123e06b324af873183d90111101ced005dc64e174" ||
        sha256 ==
        "eb845ac2e2b30d73e41be4eb80d603758eafd8c21d9991bf35ff27d77d566db5";
}

// Both audited ELFs bind init_task here and its immutable PID 0 at offset
// 0x758. Every other task pointer requires a live read.
inline std::optional<std::int32_t> known_linux54_boot_task_pid(
    std::string_view kernel_sha256, std::uint64_t pointer)
{
    if (audited_linux54_scheduler_kernel(kernel_sha256) &&
        pointer == 0xffffffff81e11780ULL)
        return 0;
    return std::nullopt;
}
}
