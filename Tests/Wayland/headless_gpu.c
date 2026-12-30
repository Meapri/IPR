// Preloaded into the test compositor only. Aquamarine's headless backend reports no DRM device, which
// leaves Hyprland without a buffer allocator; this points it at the render node.
#include <fcntl.h>
#include <stdlib.h>

static int renderNode(void) {
    static int descriptor = -1;
    if (descriptor < 0) {
        const char *path = getenv("IPR_RENDER_NODE");
        descriptor = open(path ? path : "/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    }
    return descriptor;
}

int _ZN10Aquamarine16CHeadlessBackend5drmFDEv(void *self) {
    (void)self;
    return renderNode();
}

int _ZN10Aquamarine16CHeadlessBackend15drmRenderNodeFDEv(void *self) {
    (void)self;
    return renderNode();
}
