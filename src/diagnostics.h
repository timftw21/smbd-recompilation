#pragma once
#include <filesystem>
#include <cstdint>
#include <string>
#include <string_view>

namespace smbd {
struct Cpu;
void initialize_diagnostics() noexcept; // Logs beside the executable.
void initialize_diagnostics(const std::filesystem::path& directory) noexcept;
// Reserves stack for a crash record on the calling Windows thread or fiber.
void reserve_diagnostic_stack() noexcept;
void diagnostic_record(std::string_view json_record) noexcept;
void diagnostic_guest(const Cpu*) noexcept;
const std::filesystem::path& diagnostic_log() noexcept;
void diagnostic_watch(unsigned slot,void* address);
std::string check_memory_watch(bool crash=false);
}
