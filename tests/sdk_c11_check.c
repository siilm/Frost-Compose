#include "sdk/fc_sdk.h"

#include <stddef.h>

/* Compile-time C11 ABI invariants */
_Static_assert(offsetof(FcRuntimeInfo, struct_size) == 0, "struct_size must be first field");
_Static_assert(offsetof(FcRuntimeInfo, abi_version) == 4, "abi_version must be second field");
_Static_assert(FC_OK == 0, "FC_OK must be 0");

int fc_c11_abi_smoke(void) {
    FcRuntimeInfo info;
    info.struct_size = (uint32_t)sizeof(info);
    info.abi_version = FC_SDK_ABI_VERSION;
    FcEntity e = NULL;
    FcTypeInfo t = NULL;
    (void)e;
    (void)t;
    return (int)info.struct_size;
}
