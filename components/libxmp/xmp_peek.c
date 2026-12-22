// Ours, not upstream: the one thing the Tracker's play-over voice needs that libxmp's public API does not
// give. The rate a sample plays at for the middle key depends on the format (8287 Hz for the Amiga family,
// 8363 Hz for ST3 / IT / XM), and only the loaded module's private data knows which.
#include "common.h"

int xmp_peek_c4rate(xmp_context opaque)
{
    const struct context_data *ctx = (const struct context_data *)opaque;
    return ctx && ctx->m.c4rate > 0 ? ctx->m.c4rate : C4_NTSC_RATE;
}
