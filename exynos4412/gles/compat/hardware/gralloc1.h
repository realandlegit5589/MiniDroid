/* MiniDroid: Android 4.1 has only gralloc 0.x; SwiftShader includes this
 * header unconditionally but uses gralloc1 only with HAVE_GRALLOC1. */
#ifndef MINIDROID_GRALLOC1_H
#define MINIDROID_GRALLOC1_H
#include <hardware/gralloc.h>
#endif
