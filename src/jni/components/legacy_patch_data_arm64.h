// AUTO-GENERATED — arm64 map-label UTF-8 patch
#ifndef LEGACY_PATCH_DATA_ARM64_H
#define LEGACY_PATCH_DATA_ARM64_H
#include <cstdint>
#include <cstddef>
namespace legacy_patch_data_arm64 {
struct Region { const char* name; uintptr_t off; const uint8_t* expect; const uint8_t* want; size_t size; };
static const uint8_t expect_map_label_bl0[4]={0x64,0x6B,0x0E,0x94};
static const uint8_t want_map_label_bl0[4]={0xAA,0x6A,0x0E,0x94};
static const uint8_t expect_map_label_bl1[4]={0xF5,0x6A,0x0E,0x94};
static const uint8_t want_map_label_bl1[4]={0x3B,0x6A,0x0E,0x94};
static const uint8_t expect_map_label_bl2[4]={0x1F,0x67,0x0E,0x94};
static const uint8_t want_map_label_bl2[4]={0x65,0x66,0x0E,0x94};
static const uint8_t expect_map_label_bl3[4]={0x53,0x68,0x0E,0x94};
static const uint8_t want_map_label_bl3[4]={0x99,0x67,0x0E,0x94};
static const Region kRegions[] = {
    {"map_label_bl0", 0x118F824ull, expect_map_label_bl0, want_map_label_bl0, 4},
    {"map_label_bl1", 0x118F9E0ull, expect_map_label_bl1, want_map_label_bl1, 4},
    {"map_label_bl2", 0x1190938ull, expect_map_label_bl2, want_map_label_bl2, 4},
    {"map_label_bl3", 0x1190468ull, expect_map_label_bl3, want_map_label_bl3, 4},
};
static const size_t kRegionCount = sizeof(kRegions)/sizeof(kRegions[0]);
} // namespace
#endif
