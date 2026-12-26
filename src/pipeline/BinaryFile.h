#pragma once
#include "core/MappedFile.h"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace snan::pipeline::io
{
namespace fs = std::filesystem;
// Keep incomplete writes out of the published cache, including on forced rebuild.
class PendingFile
{
    fs::path target_;

  public:
    fs::path temporary;
    explicit PendingFile(const fs::path &path) : target_(path)
    {
        static std::atomic_uint64_t serial{};
        temporary = path;
        temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(serial++) + L".tmp";
    }
    ~PendingFile()
    {
        if (temporary.empty()) return;
        std::error_code ec;
        fs::remove(temporary, ec);
    }
    void publish()
    {
        if (!MoveFileExW(temporary.c_str(), target_.c_str(), MOVEFILE_REPLACE_EXISTING))
            throw std::system_error(GetLastError(), std::system_category(), "Publishing " + target_.string());
        temporary.clear();
    }
};
class Writer
{
    PendingFile file_;
    std::ofstream out_;

  public:
    explicit Writer(const fs::path &path) : file_(path), out_(file_.temporary, std::ios::binary)
    {
        out_.exceptions(std::ios::badbit | std::ios::failbit);
    }
    void bytes(const void *p, size_t n)
    {
        out_.write(static_cast<const char *>(p), n);
    }
    template <class T> void number(T value)
    {
        static_assert(std::is_unsigned_v<T>);
        bytes(&value, sizeof(value));
    }
    void string(const std::string &s)
    {
        if (s.size() > 65535)
            throw std::runtime_error("Oversized cache string");
        number(uint32_t(s.size()));
        bytes(s.data(), s.size());
    }
    void finish()
    {
        out_.close();
        file_.publish();
    }
};
using ::snan::MappedFile;
class Reader
{
    std::ifstream in_;

  public:
    uint64_t remaining;
    explicit Reader(const fs::path &path) : in_(path, std::ios::binary), remaining(fs::file_size(path))
    {
        if (!in_)
            throw std::system_error(errno, std::generic_category(), "Opening " + path.string());
        in_.exceptions(std::ios::badbit | std::ios::failbit);
    }
    void bytes(void *p, size_t n)
    {
        if (n > remaining)
            throw std::runtime_error("Truncated cache file");
        in_.read(static_cast<char *>(p), n);
        remaining -= n;
    }
    template <class T> T number()
    {
        static_assert(std::is_unsigned_v<T>);
        T v;
        bytes(&v, sizeof(v));
        return v;
    }
    uint32_t count(uint32_t limit)
    {
        auto n = number<uint32_t>();
        if (n > limit || n > remaining)
            throw std::runtime_error("Invalid cache length");
        return n;
    }
    std::string string()
    {
        std::string s(count(65535), 0);
        bytes(s.data(), s.size());
        return s;
    }
    void header(uint32_t magic)
    {
        if (number<uint32_t>() != magic || number<uint32_t>() != 1)
            throw std::runtime_error("Unsupported cache format");
    }
    void finish()
    {
        if (remaining)
            throw std::runtime_error("Unexpected trailing cache data");
    }
};
} // namespace snan::pipeline::io
