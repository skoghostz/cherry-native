#pragma once
// The queue lock given back inside vkQueuePresentKHR. Android's vkQueuePresentKHR has two parts: the driver's (vkQueueSignalReleaseImageANDROID, which uses the queue) and
// then the window's queueBuffer, which waits until the GPU has finished the picture queued before this one (AOSP BufferQueueProducer.cpp, "Throttling EGL Production";
// libvulkan connects to the window as NATIVE_WINDOW_API_EGL, so it applies to Vulkan). With a busy GPU that is most of a frame, and whoever submits waits for the lock
// meanwhile. So the window's queueBuffer goes through a function of ours that gives the lock back first: the driver's part stays under the lock, as Vulkan asks, and the
// copy and its release fence are on the queue before anyone else's work.
// The layout is AOSP's system/window.h struct ANativeWindow (64-bit), the same from Android 10 to 16; it carries a magic number and its own size, and a window where either
// differs is left alone (the lock is then given back after vkQueuePresentKHR, as before)
#include <stddef.h>
#include <stdint.h>
typedef int (*vkaho_queue_fn)(void *window, void *buffer, int fence_fd);
typedef struct {
    int32_t magic, version; void *reserved[4]; void (*ref[2])(void *);   // android_native_base_t; version = sizeof(struct ANativeWindow)
    uint32_t flags; int32_t swap_interval[2]; float dpi[2]; intptr_t oem[4];
    void (*other[8])(void);   // setSwapInterval, dequeueBuffer_DEPRECATED, lockBuffer_DEPRECATED, queueBuffer_DEPRECATED, query, perform, cancelBuffer_DEPRECATED, dequeueBuffer
    vkaho_queue_fn queue; void (*cancel)(void);
} vkaho_window;
enum { VKAHO_MAGIC = '_' << 24 | 'w' << 16 | 'n' << 8 | 'd' };
_Static_assert(sizeof(void *) != 8 || (offsetof(vkaho_window, queue) == 176 && sizeof(vkaho_window) == 192), "struct ANativeWindow");
// Puts mine in place of the window's queueBuffer and leaves the window's own in *real. 1 = in place (now or already), 0 = the window was left as it is
static inline int vkaho_hook(void *window, vkaho_queue_fn mine, vkaho_queue_fn *real) {
    vkaho_window *w = window;
    if (sizeof(void *) != 8 || !w || w->magic != VKAHO_MAGIC || w->version != (int32_t)sizeof *w || !w->queue) return 0;
    if (w->queue == mine) return 1;
    if (*real && *real != w->queue) return 0;   // (one kind of window only: every Surface has the same function)
    *real = w->queue; w->queue = mine;
    return 1;
}
