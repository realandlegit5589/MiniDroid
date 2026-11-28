/*
 * MiniDroid: Android 4.1 (API 16) implementation of the libnativewindow
 * "vndk/window.h" functions SwiftShader uses, on top of the Jelly Bean
 * struct ANativeWindow function-pointer interface (system/window.h).
 *
 * Jelly Bean has no sync fences: buffers are ready when dequeueBuffer
 * returns, but must be locked with lockBuffer() before rendering.
 */
#ifndef MINIDROID_VNDK_WINDOW_H
#define MINIDROID_VNDK_WINDOW_H

#include <system/window.h>

static inline void ANativeWindow_acquire(struct ANativeWindow *w)
{
    w->common.incRef(&w->common);
}

static inline void ANativeWindow_release(struct ANativeWindow *w)
{
    w->common.decRef(&w->common);
}

static inline int ANativeWindow_dequeueBuffer(struct ANativeWindow *w,
                                              struct ANativeWindowBuffer **buffer,
                                              int *fenceFd)
{
    int ret = w->dequeueBuffer(w, buffer);
    if (fenceFd) {
        *fenceFd = -1;
    }
    if (ret == 0) {
        ret = w->lockBuffer(w, *buffer);
    }
    return ret;
}

static inline int ANativeWindow_queueBuffer(struct ANativeWindow *w,
                                            struct ANativeWindowBuffer *buffer,
                                            int fenceFd)
{
    (void)fenceFd;
    return w->queueBuffer(w, buffer);
}

static inline int ANativeWindow_cancelBuffer(struct ANativeWindow *w,
                                             struct ANativeWindowBuffer *buffer,
                                             int fenceFd)
{
    (void)fenceFd;
    return w->cancelBuffer(w, buffer);
}

static inline int ANativeWindow_setUsage(struct ANativeWindow *w, uint64_t usage)
{
    return native_window_set_usage(w, (int)usage);
}

static inline int32_t ANativeWindow_getWidth(struct ANativeWindow *w)
{
    int value = -1;
    return w->query(w, NATIVE_WINDOW_WIDTH, &value) == 0 ? value : -1;
}

static inline int32_t ANativeWindow_getHeight(struct ANativeWindow *w)
{
    int value = -1;
    return w->query(w, NATIVE_WINDOW_HEIGHT, &value) == 0 ? value : -1;
}

#endif
