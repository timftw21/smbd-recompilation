#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <cstring>
#include <stdexcept>

namespace smbd {
using Bytes = std::span<const std::byte>;
// Shared by the settings reader, file picker and standalone installers.
inline constexpr std::size_t settings_path_capacity=2048,settings_byte_limit=16*1024;

class File {
public:
    explicit File(const std::filesystem::path& path);
    std::uint64_t size() const { return size_; }
    void check(std::uint64_t offset, std::uint64_t count) const;
    void read(std::uint64_t offset, std::span<std::byte> output);
    std::vector<std::byte> read(std::uint64_t offset, std::size_t count);
private:
    std::ifstream stream_;
    std::uint64_t size_;
};

std::uint16_t u16(Bytes bytes, std::size_t offset);
std::uint32_t u32(Bytes bytes, std::size_t offset);
std::string utf8(std::wstring_view text);
std::string utf8(std::u16string_view text);
inline std::string utf8(std::string_view text) {return std::string(text);}
std::string path_text(const std::filesystem::path&);
std::wstring wide(std::string_view);
// Valid UTF-8 text of an exception. Filesystem errors use the Windows ANSI code page.
std::string error_text(const std::exception&);
std::u16string utf16(std::string_view);
inline void copy_text(char* output,std::size_t capacity,std::string_view text) {
    if(text.size()>=capacity) throw std::runtime_error("Text exceeds destination capacity");
    std::memcpy(output,text.data(),text.size());output[text.size()]=0;
}
std::filesystem::path utf8_path(std::string_view text);
std::string json(std::string_view text);
std::string hex32(std::uint32_t value);
std::string hex_bytes(Bytes bytes);
std::string hash(File& file, std::uint64_t offset, std::uint64_t count,
                 bool sha1 = false, Bytes prefix = {});
std::string hash(File* file, std::uint64_t offset, std::uint64_t count, bool sha1, Bytes prefix);
std::string sha256(Bytes data); // Uppercase hexadecimal, as hash() returns.
void copy(File& file, std::uint64_t offset, std::uint64_t count,
          const std::filesystem::path& output);
void write_text(const std::filesystem::path& output, std::string_view text, bool replace);
}
