#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <filesystem>
#include <span>
#include <system_error>

namespace snan
{
// A finished file as memory. Pages arrive as they are read, from any thread.
class MappedFile
{
    HANDLE file_ = INVALID_HANDLE_VALUE, map_{};
    const uint8_t *data_{};
    size_t size_{};

  public:
    MappedFile() = default;
    explicit MappedFile(const std::filesystem::path &path)
    {
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER size{};
        if (file_ != INVALID_HANDLE_VALUE && GetFileSizeEx(file_, &size) && size.QuadPart &&
            (map_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr)) != nullptr &&
            (data_ = static_cast<const uint8_t *>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0))) != nullptr)
        {
            size_ = size_t(size.QuadPart);
            return;
        }
        const auto error = GetLastError();
        close();
        throw std::system_error(int(error), std::system_category(), "Mapping " + path.string());
    }
    MappedFile(const MappedFile &) = delete;
    MappedFile &operator=(const MappedFile &) = delete;
    ~MappedFile() { close(); }
    void close()
    {
        if (data_) UnmapViewOfFile(data_);
        if (map_) CloseHandle(map_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
        data_ = nullptr, map_ = nullptr, file_ = INVALID_HANDLE_VALUE, size_ = 0;
    }
    std::span<const uint8_t> bytes() const { return {data_, size_}; }
};
} // namespace snan
