/* MiniDroid: Android 4.1 has no sync fences; window buffers are never fenced. */
#ifndef MINIDROID_SYNC_H
#define MINIDROID_SYNC_H

static inline int sync_wait(int fd, int timeout)
{
    (void)fd;
    (void)timeout;
    return 0;
}

#endif
