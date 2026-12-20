#pragma once

#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

// Overlay plane for the camera pages' kmssink.
//
// Plane IDs and their order differ between kernels (79/93 on older ones, 82/98/114/130/146 on
// Hardkernel's 6.1.141), so a fixed ID or position breaks after a kernel change. Android Auto
// (openauto GSTVideoOutput) takes the first free overlay plane that can scan out NV12. The camera
// pages must not use that one: AA's kmssink keeps it while its page is hidden, and two sinks on
// one plane means no camera video. So this picks another free overlay plane that supports
// `fourcc`, preferring NV12-capable (Esmart) windows, which are known to work for video.
// DASH_CAMERA_PLANE=<id> overrides. Returns `fallback` if nothing suitable is found.
inline int dash_camera_plane(uint32_t fourcc, int fallback)
{
    if (const char *env = std::getenv("DASH_CAMERA_PLANE")) {
        int id = std::atoi(env);
        if (id > 0)
            return id;
    }
    int fd = ::open("/dev/dri/card0", O_RDWR);
    if (fd < 0)
        return fallback;

    int result = fallback;
    // Without DRM_CLIENT_CAP_UNIVERSAL_PLANES this list has overlay planes only.
    drmModePlaneRes *planes = drmModeGetPlaneResources(fd);
    if (planes) {
        auto supports = [](drmModePlane *plane, uint32_t format) {
            for (uint32_t i = 0; i < plane->count_formats; i++)
                if (plane->formats[i] == format)
                    return true;
            return false;
        };
        uint32_t aaPlane = 0;       // first NV12 plane: Android Auto's
        uint32_t bestNV12 = 0;      // another NV12-capable plane supporting fourcc
        uint32_t bestOther = 0;     // any other plane supporting fourcc
        for (uint32_t p = 0; p < planes->count_planes; p++) {
            drmModePlane *plane = drmModeGetPlane(fd, planes->planes[p]);
            if (!plane)
                continue;
            const bool nv12 = supports(plane, DRM_FORMAT_NV12);
            if (nv12 && aaPlane == 0) {
                aaPlane = plane->plane_id;
            }
            else if (plane->crtc_id == 0 && supports(plane, fourcc)) {
                if (nv12 && bestNV12 == 0)
                    bestNV12 = plane->plane_id;
                else if (!nv12 && bestOther == 0)
                    bestOther = plane->plane_id;
            }
            drmModeFreePlane(plane);
        }
        if (bestNV12)
            result = bestNV12;
        else if (bestOther)
            result = bestOther;
        drmModeFreePlaneResources(planes);
    }
    ::close(fd);
    return result;
}
