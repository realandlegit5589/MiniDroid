/* MiniDroid: in Android 4.1, buffer_handle_t lives in system/window.h. */
#ifndef MINIDROID_COMPAT_NATIVE_HANDLE_H
#define MINIDROID_COMPAT_NATIVE_HANDLE_H
#include_next <cutils/native_handle.h>
#include <system/window.h>
#endif
