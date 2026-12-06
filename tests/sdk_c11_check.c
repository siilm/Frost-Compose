#include "sdk/fc_sdk.h"

#include <stddef.h>

/* Compile-time C11 ABI invariants */
_Static_assert(offsetof(FcRuntimeInfo, struct_size) == 0, "FcRuntimeInfo::struct_size must be first");
_Static_assert(offsetof(FcRuntimeInfo, abi_version) == 4, "FcRuntimeInfo::abi_version must be second");
_Static_assert(offsetof(FcCameraPose, struct_size) == 0, "FcCameraPose::struct_size must be first");
_Static_assert(offsetof(FcCameraPose, abi_version) == 4, "FcCameraPose::abi_version must be second");
_Static_assert(offsetof(FcRayCastHit, struct_size) == 0, "FcRayCastHit::struct_size must be first");
_Static_assert(offsetof(FcRayCastHit, abi_version) == 4, "FcRayCastHit::abi_version must be second");
_Static_assert(offsetof(FcHostApi, struct_size) == 0, "FcHostApi::struct_size must be first");
_Static_assert(offsetof(FcHostApi, abi_version) == 4, "FcHostApi::abi_version must be second");
_Static_assert(offsetof(FcConflictInfo, struct_size) == 0, "FcConflictInfo::struct_size must be first");
_Static_assert(offsetof(FcConflictInfo, abi_version) == 4, "FcConflictInfo::abi_version must be second");
_Static_assert(offsetof(FcHostApi, claim_resource) > offsetof(FcHostApi, get_game_window),
               "v2 FcHostApi members must be strictly appended after v1 fields");
_Static_assert(FC_OK == 0, "FC_OK must be 0");
_Static_assert(FC_ERR_CONFLICT == -9, "FC_ERR_CONFLICT must be -9");
_Static_assert(FC_ERR_YIELDED == -10, "FC_ERR_YIELDED must be -10");

int fc_c11_abi_smoke(void) {
    FcRuntimeInfo info;
    info.struct_size = (uint32_t)sizeof(info);
    info.abi_version = FC_SDK_ABI_VERSION;

    FcCameraPose pose;
    pose.struct_size = (uint32_t)sizeof(pose);
    pose.abi_version = FC_SDK_ABI_VERSION;

    FcConflictInfo conflict;
    conflict.struct_size = (uint32_t)sizeof(conflict);
    conflict.abi_version = FC_SDK_ABI_VERSION;
    conflict.existing_mode = (uint32_t)FC_ACCESS_REPLACE;

    FcHostApi api;
    api.struct_size = (uint32_t)sizeof(api);
    api.abi_version = FC_SDK_ABI_VERSION;

    FcEntity e = NULL;
    FcTypeInfo t = NULL;
    (void)e;
    (void)t;
    return (int)(info.struct_size + pose.struct_size + conflict.struct_size + api.struct_size);
}
