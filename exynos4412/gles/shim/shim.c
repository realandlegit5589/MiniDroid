/*
 * MiniDroid GL dispatch driver ("minidroid" in /system/lib/egl/egl.cfg).
 *
 * Android 4.1's libEGL loads a single GL driver for every process.  Under
 * QEMU's TCG, SurfaceFlinger's full-screen composition is several times
 * faster on Android's own pixelflinger renderer (libGLES_android, GLES 1.x
 * only) than on SwiftShader, while apps need SwiftShader for GLES 2.0
 * (hwui, TouchWiz effects).  This library exports every EGL/GL entry point
 * as a trampoline (see gen_trampolines.py) and binds them, when loaded, to
 * the backend chosen for the current process:
 *
 *   surfaceflinger, bootanimation  ->  libGLES_android.so
 *   everything else                ->  lib{EGL,GLESv1_CM,GLESv2}_swiftshader.so
 *
 * Setting the property debug.minidroid.gl to "android" or "swiftshader"
 * forces one backend everywhere (takes effect for newly started processes).
 *
 * Built three times, with SHIM_API set to the SwiftShader library name.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include <android/log.h>

#define LOG_TAG "minidroid-gl"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define EGL_DIR "/system/lib/egl/"
#define STR2(x) #x
#define STR(x) STR2(x)

extern void *minidroid_gl_table[];
extern const char *const minidroid_gl_names[];

/* libcutils (present in /system/lib on every Android release) */
int property_get(const char *key, char *value, const char *default_value);

/* Bound to entry points the chosen backend does not implement. */
static int unimplemented(void)
{
    return 0;
}

static int use_pixelflinger(void)
{
    static const char *const compositors[] = {
        "/system/bin/surfaceflinger", "/system/bin/bootanimation",
    };
    char prop[92] = "";
    char cmdline[128] = "";
    int fd, n;

    property_get("debug.minidroid.gl", prop, "");
    if (!strcmp(prop, "android")) {
        return 1;
    }
    if (!strcmp(prop, "swiftshader")) {
        return 0;
    }

    fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    n = read(fd, cmdline, sizeof(cmdline) - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    cmdline[n] = 0;
    for (unsigned i = 0; i < sizeof(compositors) / sizeof(compositors[0]); i++) {
        if (!strcmp(cmdline, compositors[i])) {
            return 1;
        }
    }
    return 0;
}

__attribute__((constructor)) static void minidroid_gl_bind(void)
{
    const char *path = use_pixelflinger() ? EGL_DIR "libGLES_android.so"
                                          : EGL_DIR "lib" STR(SHIM_API) "_swiftshader.so";
    void *dso = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    unsigned bound = 0, i;

    if (!dso) {
        LOGE("%s: cannot load %s: %s", STR(SHIM_API), path, dlerror());
    }
    for (i = 0; minidroid_gl_names[i]; i++) {
        void *f = dso ? dlsym(dso, minidroid_gl_names[i]) : NULL;
        if (f) {
            bound++;
        }
        minidroid_gl_table[i] = f ? f : (void *)unimplemented;
    }
    LOGI("%s -> %s (%u/%u entry points)", STR(SHIM_API), path, bound, i);
}
