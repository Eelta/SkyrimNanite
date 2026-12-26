#include "StockObjectLod.h"
#include "BsaReader.h"

#include <charconv>
#include <fstream>
#include <stdexcept>

namespace snan::world {
namespace {
namespace fs = std::filesystem;

bool coordinate(std::string_view text, int level) {
    int value{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && end == text.data() + text.size() && value % level == 0 && std::to_string(value) == text;
}

// Accept only canonical object names. Never turn arbitrary archive keys into paths.
bool tileName(std::string_view name) {
    if (name.size() < 17 || !name.starts_with("tamriel.") || !name.ends_with(".bto")) return false;
    name.remove_prefix(8);
    name.remove_suffix(4);
    const auto dot = name.find('.');
    if (dot == name.npos) return false;
    const auto level = name.substr(0, dot);
    if (level != "4" && level != "8" && level != "16") return false;
    const int cells = level == "4" ? 4 : level == "8" ? 8 : 16;
    name.remove_prefix(dot + 1);
    const auto sep = name.find('.');
    return sep != name.npos && coordinate(name.substr(0, sep), cells) && coordinate(name.substr(sep + 1), cells);
}
}

std::size_t StageStockObjectLod(const fs::path& archive, const fs::path& output) {
    const BsaReader reader(archive);
    constexpr auto directory = R"(meshes\terrain\tamriel\objects)";
    constexpr std::string_view signature = "Gamebryo File Format, Version 20.2.0.7\n";
    const auto files = reader.FilesIn(directory);
    if (!fs::create_directory(output))
        throw std::runtime_error("Stock object stage must be a new directory");
    std::size_t count = 0;
    std::vector<uint8_t> bytes;
    for (const auto& name : files) {
        if (!name.ends_with(".bto")) continue;
        if (!tileName(name)) throw std::runtime_error("Unexpected stock object tile: " + name);
        if (!reader.ReadFile(std::string(directory) + "\\" + name, bytes) || bytes.size() < 60 ||
            !std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).starts_with(signature))
            throw std::runtime_error("Unreadable stock object tile: " + name);
        std::ofstream file(output / name, std::ios::binary | std::ios::noreplace);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        file.close();
        if (!file) throw std::runtime_error("Could not stage stock object tile: " + name);
        ++count;
    }
    if (!count) throw std::runtime_error("No stock Tamriel object tiles found");
    return count;
}
}
