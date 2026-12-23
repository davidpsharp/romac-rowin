#ifndef ROMAC_DRM_MODE_H
#define ROMAC_DRM_MODE_H
#include <stdint.h>
struct drm_mode_create_dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct drm_mode_destroy_dumb { uint32_t handle; };
#endif
