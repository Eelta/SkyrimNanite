#pragma once
#include "viewer/ReplayFrame.h"
#include <algorithm>
#include <cmath>
#include <istream>
#include <locale>
#include <optional>
#include <utility>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace snan::viewer::benchmark {
// Keep the loaded CELL grid independent of the eye for free camera and
// delayed grid transitions. Each label becomes an output file stem.
struct TerrainPose {
    std::string name;
    DirectX::XMFLOAT3 eye{}, target{};
    std::optional<std::pair<int, int>> grid;
    std::optional<Camera> capture;
};

// Archived views contain the loaded CELL mask, not live LAND vertices.
// Reconstruct the *predicted* native perimeter from the independent
// pre-reconciliation heights. PrepareBoundary still validates every join.
inline world::TerrainBoundary ReplayBoundary(std::span<const world::TerrainPerimeter> pages,
    std::span<const world::NativeTerrainHeight> native, world::LandCoord center)
{
    world::TerrainBoundary boundary(center);
    for (std::size_t index = 0; index < pages.size(); ++index) {
        const auto& page = pages[index];
        if (std::abs(page.x - center.first) > 2 || std::abs(page.y - center.second) > 2) continue;
        // AddCell copies the four outer edges, including the duplicated
        // endpoints where the native quadrants meet.
        std::array<std::uint16_t, 33 * 33> samples{};
        for (unsigned i = 0; i <= 32; ++i) {
            samples[i] = page.Height(i, 0);
            samples[32 * 33 + i] = page.Height(i, 32);
            samples[i * 33] = page.Height(0, i);
            samples[i * 33 + 32] = page.Height(32, i);
        }
        auto edge = std::lower_bound(native.begin(), native.end(), index,
            [](const auto& e, auto key) { return e.page < key; });
        for (; edge != native.end() && edge->page == index; ++edge)
            samples.at(edge->sample) = edge->height;
        float heights[4][289];
        for (unsigned q = 0; q < 4; ++q)
            for (unsigned i = 0; i < 289; ++i) {
                const unsigned x = 16 * (q % 2) + i % 17, y = 16 * (q / 2) + i / 17;
                heights[q][i] = 2.f * samples[y * 33 + x] - 65536.f;
            }
        if (!boundary.AddCell({page.x, page.y}, heights, 0.f))
            throw std::runtime_error("Invalid replay CELL boundary");
    }
    if (!boundary.Complete()) throw std::runtime_error("Incomplete replay CELL boundary");
    return boundary;
}

// Only accept solid native 5x5 squares. Trailing words may describe
// enable-parent state and do not belong to the 256x256 world mask.
inline world::LandCoord ReplayGrid(std::span<const std::uint32_t> mask)
{
    if (mask.size() < kCellMaskWords) throw std::runtime_error("Missing terrain replay CELL mask");
    constexpr int side = kCellGridSide;
    int xmin = side, ymin = side, xmax = -1, ymax = -1, count = 0;
    for (int i = 0; i < side * side; ++i) {
        if (mask[i / 32] & (1u << (i % 32))) continue;
        xmin = std::min(xmin, i % side);
        xmax = std::max(xmax, i % side);
        ymin = std::min(ymin, i / side);
        ymax = std::max(ymax, i / side);
        ++count;
    }
    if (count != 25 || xmax - xmin != 4 || ymax - ymin != 4)
        throw std::runtime_error("Expected a solid 5x5 terrain replay CELL mask");
    return {xmin + 2 - side / 2, ymin + 2 - side / 2};
}

// At a grid crossing, some of the incoming LAND can be attached before
// its objects. Never infer which side moved from a partial object mask.
// The old and current centers must both come from the same capture log.
struct TerrainMove {
    world::LandCoord previous{}, current{};
};

inline world::LandCoord ReplayCrossing(std::span<const std::uint32_t> mask, TerrainMove move)
{
    constexpr int side = kCellGridSide;
    const auto inRange = [](int x) { return x >= 2 - side / 2 && x < side / 2 - 2; };
    const auto [x0, y0] = move.previous;
    const auto [x1, y1] = move.current;
    if (mask.size() < kCellMaskWords || !inRange(x0) || !inRange(y0) || !inRange(x1) || !inRange(y1) ||
        std::max(std::abs(x1 - x0), std::abs(y1 - y0)) != 1)
        throw std::runtime_error("Expected two adjacent complete terrain grids and a replay CELL mask");
    bool pending = false;
    for (int i = 0; i < side * side; ++i) {
        const int x = i % side - side / 2, y = i / side - side / 2;
        const bool native = (mask[i / 32] & (1u << (i % 32))) == 0;
        const bool current = std::abs(x - x1) <= 2 && std::abs(y - y1) <= 2;
        if (native == current) continue;
        if (native || (std::abs(x - x0) <= 2 && std::abs(y - y0) <= 2))
            throw std::runtime_error("Object exclusions changed outside the incoming terrain strip");
        pending = true;
    }
    if (!pending) throw std::runtime_error("Expected pending objects on the incoming terrain strip");
    return move.current;
}

// Rotate the history view about the fixed eye. For a capture, rotate
// the world in the opposite direction before its recorded projection.
// The eye can differ from the floating origin, even in a stationary shot.
inline Camera TurnCamera(Camera camera, float degrees)
{
    using namespace DirectX;
    const auto rotation = XMMatrixRotationZ(XMConvertToRadians(degrees));
    const auto turn = [&](XMFLOAT3& v) {
        XMStoreFloat3(&v, XMVector3TransformNormal(XMLoadFloat3(&v), rotation));
    };
    turn(camera.forward);
    turn(camera.up);
    if (camera.recorded) {
        auto& p = *camera.recorded;
        const auto eye = XMVectorSubtract(XMLoadFloat3(&camera.position), XMLoadFloat3(&p.posAdjust));
        const auto local = XMMatrixMultiply(XMMatrixTranslationFromVector(XMVectorNegate(eye)),
                                            XMMatrixTranspose(rotation));
        const auto world = XMMatrixMultiply(local, XMMatrixTranslationFromVector(eye));
        XMStoreFloat4x4(&p.viewProj, XMMatrixMultiply(world, XMLoadFloat4x4(&p.viewProj)));
    }
    return camera;
}

inline Camera ReplayCamera(const ReplayFrame& frame, unsigned width, unsigned height)
{
    const auto& p = frame.params;
    const auto& m = p.viewProj;
    const auto& eye = p.cameraWorldPos;
    const auto& adjust = p.posAdjust;
    if (frame.world != 0x3cu || p.viewport.Width != float(width) || p.viewport.Height != float(height) ||
        p.distantRenderScale != 1.f || !(p.zNear > 0 && p.zNear < p.zFar && p.zFar < 1e9f) ||
        !(p.projY > 0 && p.projY < 1e5f))
        throw std::runtime_error("Expected a full-scale Tamriel capture with matching viewport");
    for (const auto& row : m.m)
        for (float value : row)
            if (!(std::abs(value) < 1e9f)) throw std::runtime_error("Invalid terrain replay matrix");
    for (float v : {eye.x, eye.y, eye.z, adjust.x, adjust.y, adjust.z})
        if (!(std::abs(v) < 1e7f)) throw std::runtime_error("Invalid terrain replay eye");
    const auto matrix = DirectX::XMLoadFloat4x4(&m);
    const float determinant = DirectX::XMVectorGetX(DirectX::XMMatrixDeterminant(matrix));
    if (!(std::abs(m._14 * m._14 + m._24 * m._24 + m._34 * m._34 - 1.f) < 0.001f) ||
        !std::isfinite(determinant) || determinant == 0)
        throw std::runtime_error("Expected perspective terrain replay");
    Camera camera;
    camera.position = eye;
    camera.forward = {m._14, m._24, m._34};
    camera.zNear = p.zNear;
    camera.zFar = p.zFar;
    camera.recorded = Camera::RelativeProjection{m, adjust, p.projY};
    return camera;
}

inline std::vector<TerrainPose> ReadTerrainViews(std::istream& input,
    const std::filesystem::path* replayList = nullptr, unsigned width = 0, unsigned height = 0)
{
    std::vector<TerrainPose> poses;
    std::string line;
    for (unsigned number = 1; std::getline(input, line); ++number) {
        const auto start = line.find_first_not_of(" \t\r");
        if (start == std::string::npos || line[start] == '#') continue;
        const auto invalid = [&] {
            throw std::runtime_error("Invalid terrain view on line " + std::to_string(number));
        };
        if (line.size() > 512 || poses.size() >= 128) invalid();
        std::istringstream row(line);
        row.imbue(std::locale::classic());
        TerrainPose pose;
        auto& [name, eye, target, grid, capture] = pose;
        if (!(row >> name >> std::ws)) invalid();
        if (row.peek() == 'r') {
            std::string kind, file;
            if (!replayList || !(row >> kind >> file) || kind != "replay" ||
                !file.ends_with(".snview") || file.starts_with('/') || file.find("..") != std::string::npos ||
                file.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./-") != std::string::npos)
                invalid();
            std::optional<TerrainMove> move;
            if (!(row >> std::ws).eof()) {
                std::string mode;
                auto& [from, to] = move.emplace();
                if (!(row >> mode >> from.first >> from.second >> to.first >> to.second) ||
                    mode != "crossing" || !(row >> std::ws).eof()) invalid();
            }
            const auto frame = ReadReplay(replayList->parent_path() / file);
            capture = ReplayCamera(frame, width, height);
            grid = move ? ReplayCrossing(frame.cellMask, *move) : ReplayGrid(frame.cellMask);
            eye = capture->position;
            const auto& f = capture->forward;
            target = {eye.x + f.x * 4096, eye.y + f.y * 4096, eye.z + f.z * 4096};
        } else {
            if (!(row >> eye.x >> eye.y >> eye.z >> target.x >> target.y >> target.z)) invalid();
            if (!(row >> std::ws).eof()) {
                int x{}, y{};
                if (!(row >> x >> y) || !(row >> std::ws).eof() || x < -128 || x >= 128 || y < -128 || y >= 128)
                    invalid();
                grid.emplace(x, y);
            }
            for (float v : {eye.x, eye.y, eye.z, target.x, target.y, target.z})
                if (!(std::abs(v) < 1e7f)) invalid();
            if (eye.x == target.x && eye.y == target.y) invalid();
        }
        if (!poses.empty() && poses.front().capture.has_value() != capture.has_value()) invalid();
        if (name.size() > 40 || name.front() < 'a' || name.front() > 'z' ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos ||
            name == "con" || name == "aux" || name == "prn" || name == "nul" ||
            (name.size() == 4 && (name.starts_with("com") || name.starts_with("lpt")) &&
             name[3] >= '0' && name[3] <= '9')) invalid();
        for (const auto& prior : poses)
            if (name == prior.name) invalid();
        poses.push_back(pose);
    }
    if (!input.eof() || input.bad() || poses.empty())
        throw std::runtime_error("Unreadable or empty terrain view list");
    return poses;
}
} // namespace snan::viewer::benchmark
