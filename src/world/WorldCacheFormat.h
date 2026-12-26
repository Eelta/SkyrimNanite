#pragma once
#include "EsmWorldScanner.h"

namespace snan::world {
// SWLD v1 (little endian): magic, u32 version, u64 loadOrderHash, u32 world,
// u32 meshCount, u32 instanceCount. Each mesh is u32 type, u32 byte length,
// normalized path bytes. Fixed-width instance records follow in WorldInstance member order.
// SWLD v2 appends u32 count and sorted SnowProjection records (u32 baseFormId, f32 angle, f32 strength).
// SWLD v3 additionally appends a SnowLodMaterial (f32 scale, bias and noise UV scale) for custom HD snow.
// The mesh and instance records remain byte-identical to v1.
// SWLD v5 follows the v3 snow prefix with one SnowLayerMaterial per projection, in the same order: the
// winning material's own scale, bias, noise UV scale and bump scale (4 x f32). The v4 city block then follows only when there are city houses.
// SWLD v4 always includes the v3 snow prefix, then a bounded, nonempty
// (count:u32, XXH64:u64, CityHouse[count]) block. The hash covers the block's
// records seeded by loadOrderHash. No changes to regular placement ownership.
bool IsValidCityHouse(const ScannedWorldspace& world, const CityHouse& house);
using SwldInstanceRecord = WorldInstance;
void SaveSwldFile(const std::filesystem::path& path, const ScannedWorldspace& world);
ScannedWorldspace LoadSwldFile(const std::filesystem::path& path);
}

