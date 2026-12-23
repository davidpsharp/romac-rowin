/* stand-in for Linux's drm.h: only what rol-3d.c names (its overlay never
   runs on a Mac) */
#ifndef ROMAC_DRM_H
#define ROMAC_DRM_H
#include <stdint.h>
#include <sys/ioctl.h>
struct drm_prime_handle { uint32_t handle, flags; int32_t fd; };
#define DRM_CLOEXEC O_CLOEXEC
#define DRM_RDWR O_RDWR
#define DRM_IOCTL_DROP_MASTER 0x7fff0001ul
#define DRM_IOCTL_PRIME_HANDLE_TO_FD 0x7fff0002ul
#define DRM_IOCTL_MODE_CREATE_DUMB 0x7fff0003ul
#define DRM_IOCTL_MODE_DESTROY_DUMB 0x7fff0004ul
#endif
