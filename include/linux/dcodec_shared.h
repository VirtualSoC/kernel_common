/**
 * WARNING: The contents of this file should be **IDENTICAL**
 * between host and guest modules!
*/

#ifndef DCODEC_SHARED_H
#define DCODEC_SHARED_H

#ifndef DCODEC_FUNID
#define DCODEC_FUNID
#define DCODEC_FUN_Reserved 0
#define DCODEC_FUN_InitComponent 1
#define DCODEC_FUN_DestroyComponent 2
#define DCODEC_FUN_GetComponentVersion 3
#define DCODEC_FUN_SendCommand 4
#define DCODEC_FUN_GetParameter 5
#define DCODEC_FUN_SetParameter 6
#define DCODEC_FUN_GetConfig 7
#define DCODEC_FUN_SetConfig 8
#define DCODEC_FUN_GetExtensionIndex 9
#define DCODEC_FUN_GetState 10
#define DCODEC_FUN_ComponentTunnelRequest 11
#define DCODEC_FUN_UseBuffer 12
#define DCODEC_FUN_AllocateBuffer 13
#define DCODEC_FUN_FreeBuffer 14
#define DCODEC_FUN_EmptyThisBuffer 15
#define DCODEC_FUN_FillThisBuffer 16
#define DCODEC_FUN_SetCallbacks 17
#define DCODEC_FUN_ComponentDeInit 18
#define DCODEC_FUN_UseEGLImage 19
#define DCODEC_FUN_ComponentRoleEnum 20
#define DCODEC_MAX_FUNID DCODEC_FUN_ComponentRoleEnum
#endif

#ifndef DCODEC_ID_MAPPING_ARRAY
#define DCODEC_ID_MAPPING_ARRAY
static const char *DCODEC_ID_MAPPING[] = {
    "Reserved",
    "InitComponent",
    "DestroyComponent",
    "GetComponentVersion",
    "SendCommand",
    "GetParameter",
    "SetParameter",
    "GetConfig",
    "SetConfig",
    "GetExtensionIndex",
    "GetState",
    "ComponentTunnelRequest",
    "UseBuffer",
    "AllocateBuffer",
    "FreeBuffer",
    "EmptyThisBuffer",
    "FillThisBuffer",
    "SetCallbacks",
    "ComponentDeInit",
    "UseEGLImage",
    "ComponentRoleEnum",
};
#endif

#ifndef EXPRESS_CODEC_DEVICE_NAME
#define EXPRESS_CODEC_DEVICE_NAME "/dev/express_codec"
#endif

#ifndef EXPRESS_CODEC_DEVICE_ID
#define EXPRESS_CODEC_DEVICE_ID ((uint64_t)12)
#endif

#ifndef GET_DEVICE_ID
#define GET_DEVICE_ID(id) ((id) >> 32)
#define GET_FUN_ID(id) ((id)&0xffffff)

#define FUN_NEED_SYNC(id) (((id) >> 24) & 0x1)
#define FUN_HAS_HOST_SYNC(id) (((id) >> 24) & 0x2)
#define FUN_HAS_LONG_WAIT(id) (((id) >> 24) & 0x4)

#define SYNC_FUN_ID(id) ((uint64_t)(1L << 24) | id)
#define LONG_WAIT_FUN_ID(id) ((uint64_t)(1L << 26) | id)

#define DEVICE_FUN_ID(device_id, id) (((uint64_t)device_id << 32) | id)
#endif


#endif