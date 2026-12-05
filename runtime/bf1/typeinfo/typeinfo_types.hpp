#pragma once

#include <cstddef>
#include <cstdint>

namespace fc::bf1::rtti {

/*
 * Frostbite 3 (BF1, Windows x64, MSVC ABI) RTTI raw wire layouts.
 * Never dereferenced directly — always read through fc::mem::safe_read<T>.
 * Offsets marked tentative until confirmed by live M0 BF1 probe in docs/reverse-engineering-notes.md.
 */

#pragma pack(push, 1)

struct RawTypeInfoData {
    uint64_t name_ptr;        // +0x00 const char* m_Name
    uint16_t flags;           // +0x08 uint16_t m_Flags
    uint16_t total_size;      // +0x0A uint16_t m_TotalSize
    uint32_t pad_0c;          // +0x0C
    uint64_t module_ptr;      // +0x10 ModuleInfo* m_Module
    uint16_t alignment;       // +0x18 uint16_t m_Alignment (verified on BF1OFFLINE.exe)
    uint16_t field_count;     // +0x1A uint16_t m_FieldCount (verified on BF1OFFLINE.exe)
    uint32_t pad_1c;          // +0x1C
};
static_assert(offsetof(RawTypeInfoData, name_ptr) == 0x00, "RawTypeInfoData::name_ptr offset");
static_assert(offsetof(RawTypeInfoData, flags) == 0x08, "RawTypeInfoData::flags offset");
static_assert(offsetof(RawTypeInfoData, total_size) == 0x0A, "RawTypeInfoData::total_size offset");
static_assert(offsetof(RawTypeInfoData, alignment) == 0x18, "RawTypeInfoData::alignment offset");
static_assert(offsetof(RawTypeInfoData, field_count) == 0x1A, "RawTypeInfoData::field_count offset");
static_assert(sizeof(RawTypeInfoData) == 0x20, "RawTypeInfoData size");

struct RawTypeInfo {
    uint64_t info_data_ptr;   // +0x00 TypeInfoData* m_InfoData
    uint64_t next_ptr;        // +0x08 TypeInfo* m_Next
    uint16_t runtime_id;      // +0x10 uint16_t m_RuntimeId
    uint16_t flags;           // +0x12 uint16_t m_Flags
    uint32_t pad_14;          // +0x14
};
static_assert(offsetof(RawTypeInfo, info_data_ptr) == 0x00, "RawTypeInfo::info_data_ptr offset");
static_assert(offsetof(RawTypeInfo, next_ptr) == 0x08, "RawTypeInfo::next_ptr offset");
static_assert(sizeof(RawTypeInfo) == 0x18, "RawTypeInfo size");

struct RawClassInfo {
    RawTypeInfo base;              // +0x00..0x17
    uint64_t    super_ptr;         // +0x18 ClassInfo* m_Super
    uint64_t    default_instance;  // +0x20 void* m_DefaultInstance
    uint16_t    class_id;          // +0x28 uint16_t m_ClassId
    uint16_t    last_sub_class_id; // +0x2A uint16_t m_LastSubClassId
    uint32_t    pad_2c;            // +0x2C
    uint64_t    first_derived;     // +0x30 ClassInfo* m_FirstDerivedClass
    uint64_t    next_sibling;      // +0x38 ClassInfo* m_NextSiblingClass
    uint64_t    field_infos_ptr;   // +0x40 FieldInfo** m_FieldInfos
    uint32_t    total_field_count; // +0x48 uint32_t m_TotalFieldCount
    uint32_t    pad_4c;            // +0x4C
};
static_assert(offsetof(RawClassInfo, super_ptr) == 0x18, "RawClassInfo::super_ptr offset");
static_assert(offsetof(RawClassInfo, default_instance) == 0x20, "RawClassInfo::default_instance offset");
static_assert(offsetof(RawClassInfo, class_id) == 0x28, "RawClassInfo::class_id offset");
static_assert(sizeof(RawClassInfo) == 0x50, "RawClassInfo size");

struct RawClassInfoData {
    RawTypeInfoData base;            // +0x00..0x1F
    uint64_t        super_class_ptr; // +0x20 ClassInfo* m_SuperClass
    uint64_t        create_func_ptr; // +0x28 void* m_CreateFunc (verified on BF1OFFLINE.exe)
    uint64_t        fields_ptr;      // +0x30 FieldInfoData* m_Fields (verified on BF1OFFLINE.exe)
};
static_assert(offsetof(RawClassInfoData, super_class_ptr) == 0x20, "RawClassInfoData::super_class_ptr offset");
static_assert(offsetof(RawClassInfoData, create_func_ptr) == 0x28, "RawClassInfoData::create_func_ptr offset");
static_assert(offsetof(RawClassInfoData, fields_ptr) == 0x30, "RawClassInfoData::fields_ptr offset");
static_assert(sizeof(RawClassInfoData) == 0x38, "RawClassInfoData size");

struct RawFieldInfoData {
    uint64_t name_ptr;        // +0x00 const char* m_Name
    uint16_t flags;           // +0x08 uint16_t m_Flags
    uint16_t field_offset;    // +0x0A uint16_t m_FieldOffset
    uint32_t pad_0c;          // +0x0C
    uint64_t field_type_ptr;  // +0x10 TypeInfo* m_FieldTypePtr
};
static_assert(offsetof(RawFieldInfoData, name_ptr) == 0x00, "RawFieldInfoData::name_ptr offset");
static_assert(offsetof(RawFieldInfoData, field_offset) == 0x0A, "RawFieldInfoData::field_offset offset");
static_assert(offsetof(RawFieldInfoData, field_type_ptr) == 0x10, "RawFieldInfoData::field_type_ptr offset");
static_assert(sizeof(RawFieldInfoData) == 0x18, "RawFieldInfoData size");

#pragma pack(pop)

/* Frostbite 3 BasicType codes: verified on live BF1OFFLINE.exe (ClientSoldierEntity flags=0x0035 -> 3). */
constexpr uint16_t basic_type_code(uint16_t flags) noexcept {
    return static_cast<uint16_t>((flags >> 4) & 0x1Fu);
}

constexpr uint16_t kBasicTypeClass = 3u;

} // namespace fc::bf1::rtti
