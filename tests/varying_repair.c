// Standalone driver for the shader-pair pass; all test shaders are synthetic.
// varying_repair [--geometry GS_OUT] VS FS VS_OUT FS_OUT [LIMIT [GEOMETRY_IN]]
#include "../runtime/vk_varying.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t *read_words(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long bytes = ftell(f); rewind(f);
    if (bytes < 20 || bytes % 4) { fclose(f); return NULL; }
    uint32_t *w = malloc((size_t)bytes);
    if (w && fread(w, 1, (size_t)bytes, f) != (size_t)bytes) { free(w); w = NULL; }
    fclose(f); *n = (size_t)bytes / 4; return w;
}
static int write_words(const char *path, const uint32_t *w, size_t n) {
    FILE *f = fopen(path, "wb"); if (!f) return 0;
    int ok = fwrite(w, 4, n, f) == n; return fclose(f) == 0 && ok;
}
int main(int argc, char **argv) {
    const char *geometry = NULL;
    if (argc > 2 && !strcmp(argv[1], "--geometry")) geometry = argv[2], argc -= 2, argv += 2;
    if (argc < 5 || argc > 7) return 2;
    size_t vn = 0, fn = 0, nv = 0, nf = 0, ng = 0;
    uint32_t *v = read_words(argv[1], &vn), *f = read_words(argv[2], &fn), *vo = NULL, *fo = NULL, *go = NULL;
    if (!v || !f) { free(v); free(f); return 2; }
    // The optional fifth argument is the component limit of every stage (default 128, the usual device value).
    // The optional sixth is the geometry stage's input components alone (its location limit is a quarter of it).
    unsigned limit = argc >= 6 ? (unsigned)atoi(argv[5]) : 128;
    unsigned geometry_in = argc == 7 ? (unsigned)atoi(argv[6]) : limit;
    int count;
    if (geometry) {
        VkVaryingLimits l = {limit, limit, geometry_in, limit, 1024};
        count = vk_varying_rewrite_geometry(v, vn, f, fn, &l, &vo, &nv, &go, &ng, &fo, &nf);
    } else {
        count = vk_varying_rewrite(v, vn, f, fn, limit, limit, &vo, &nv, &fo, &nf);
    }
    int written = count > 0 && write_words(argv[3], vo, nv) && write_words(argv[4], fo, nf) &&
                  (!geometry || write_words(geometry, go, ng));
    int result = count > 0 ? written ? 0 : 2 : 3;
    printf("repaired inputs: %d\n", count);
    free(v); free(f); free(vo); free(fo); free(go); return result;
}
