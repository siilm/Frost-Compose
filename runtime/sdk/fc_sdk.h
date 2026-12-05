#ifndef FROST_COMPOSE_SDK_H
#define FROST_COMPOSE_SDK_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Frost Compose C ABI Boundary (M0 Foundation Stub)
 * Pure C11 compatible; zero C++ STL, zero internal engine headers.
 * Full public mod-authoring API surface is intentionally deferred to M4.
 */

#define FC_SDK_ABI_VERSION 1u

typedef enum FcResult {
    FC_OK                   = 0,
    FC_ERR_INVALID_ARG      = -1,
    FC_ERR_ABI_MISMATCH     = -2,
    FC_ERR_NOT_INITIALIZED  = -3,
    FC_ERR_NOT_FOUND        = -4,
    FC_ERR_AMBIGUOUS        = -5,
    FC_ERR_MEMORY_READ      = -6,
    FC_ERR_BUFFER_TOO_SMALL = -7,
    FC_ERR_BUSY             = -8,
    FC_ERR_INTERNAL         = -99
} FcResult;

/* Opaque typed engine handles (never dereferenced outside runtime/bf1) */
typedef struct FcEntityHandle*   FcEntity;
typedef struct FcTypeInfoHandle* FcTypeInfo;

/* Runtime metadata snapshot returned across the C ABI boundary */
typedef struct FcRuntimeInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t pid;
    uint32_t rtti_type_count;
    uint64_t module_base;
    uint32_t module_size;
    uint32_t ipc_running;
    char     version[32];
} FcRuntimeInfo;

#if defined(_WIN32)
  #if defined(FC_RUNTIME_EXPORTS)
    #define FC_API __declspec(dllexport)
  #else
    #define FC_API __declspec(dllimport)
  #endif
#else
  #define FC_API
#endif

/* Query runtime status across C ABI (out_info->struct_size must be set by caller). */
FC_API FcResult fc_runtime_get_info(FcRuntimeInfo* out_info);

/* Request clean asynchronous unload of fc_runtime.dll. */
FC_API FcResult fc_runtime_request_unload(void);

#ifdef __cplusplus
}
#endif

#endif /* FROST_COMPOSE_SDK_H */
