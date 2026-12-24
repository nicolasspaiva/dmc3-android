// Cópias de memória do jogo feitas pela libc do aparelho. As versões do Xbox 360 copiam de 8 em 8 bytes ou
// com instruções vetoriais e de cache, que recompiladas viram uma sequência longa de trocas de bytes: na luta
// da Missão 1 elas eram 23% do tempo da thread do jogo.
#include "kernel.h"

#include <cstring>

GUEST_DECLARE_ORIGINAL(8258FCB0);   // memcpy(dest, src, count)
GUEST_DECLARE_ORIGINAL(824699D0);   // XMemCpyStreaming(dest, src, count)

namespace
{
    // destino à frente da fonte e dentro dela: o resultado depende de como a original avança
    bool OverlapsForward(uint32_t dest, uint32_t src, uint32_t count) { return dest != src && dest - src < count; }
    bool Overlaps(uint32_t dest, uint32_t src, uint32_t count) { return dest - src < count || src - dest < count; }
}

GUEST_OVERRIDE(8258FCB0)
{
    uint32_t dest = ctx.r3.u32, src = ctx.r4.u32, count = ctx.r5.u32;
    if (OverlapsForward(dest, src, count))
        return GUEST_ORIGINAL(8258FCB0)(ctx, base);
    memmove(base + dest, base + src, count);   // devolve o destino, que já está em r3
}

GUEST_OVERRIDE(824699D0)
{
    uint32_t dest = ctx.r3.u32, src = ctx.r4.u32, count = ctx.r5.u32;
    if (Overlaps(dest, src, count))
        return GUEST_ORIGINAL(824699D0)(ctx, base);
    memcpy(base + dest, base + src, count);
}
