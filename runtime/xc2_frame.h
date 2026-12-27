// XC2 draws its scene inside the frame it also uses for the interface. Enlarge the frame,
// never the scene viewport beyond the frame. The present scales that image to the window.
#pragma once

// Validate both sides before replacing the caller's default. Stop at the
// dimension limit so even a very long invalid value cannot wrap around.
static inline int xc2_frame_size(const char *s, unsigned *width, unsigned *height) {
    if (!s) return 0;
    unsigned w = 0, h = 0;
    while (*s >= '0' && *s <= '9') {
        w = 10 * w + (*s++ - '0');
        if (w > 7680) return 0;
    }
    if (w < 426 || *s++ != 'x') return 0;
    while (*s >= '0' && *s <= '9') {
        h = 10 * h + (*s++ - '0');
        if (h > 4320) return 0;
    }
    if (h < 240 || *s) return 0;
    *width = w;
    *height = h;
    return 1;
}

static inline unsigned xc2_frame_gcd(unsigned a, unsigned b) {
    while (b) { unsigned t = a % b; a = b; b = t; }
    return a;
}

// Start with a valid, even output size. Keep the exact aspect ratio, both sides even and
// the dimensions within the same limits as output_res. The heap ceiling can limit the gain.
static inline void xc2_supersample(unsigned *width, unsigned *height, unsigned percent, unsigned max_pixels) {
    unsigned w = *width, h = *height;
    unsigned g = xc2_frame_gcd(w, h);
    unsigned x = w / g, y = h / g;
    // At least one reduced side is odd. Only even multiples have two even sides.
    unsigned n = g * percent / 100 & ~1u;
    while (n > g && (x * n > 7680 || y * n > 4320 || x * n * y * n > max_pixels)) n -= 2;
    if (n > g) {
        *width = x * n;
        *height = y * n;
    }
}
