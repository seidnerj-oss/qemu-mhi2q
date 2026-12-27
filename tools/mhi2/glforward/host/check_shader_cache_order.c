/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Shader lookup order: a decoded MHI2_SHADER_CACHE entry (the
 * firmware's own program) wins over the built-in table; the table wins over
 * a cache stand-in; a stand-in still serves a hash the table lacks. */
#define main glhost_main
#include "glhost.c"
#undef main
#include <assert.h>
#include <unistd.h>

static void put(const char *dir, const char *name, const char *text)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *file = fopen(path, "w");
    assert(file && fputs(text, file) >= 0 && !fclose(file));
}

int main(void)
{
    char dir[] = "/tmp/check-shader-cache-XXXXXX";
    assert(mkdtemp(dir));
    setenv("MHI2_SHADER_CACHE", dir, 1);
    const uint64_t eal = UINT64_C(0xbe9a59fd807338cb);
    const struct ShaderTranslation *builtin = find_shader(eal, 784);
    assert(builtin);

    unsigned mode; char *owned; const char *origin, *text;
    put(dir, "be9a59fd807338cb-784.glsl", "/* decoded be9a59fd */\n");
    put(dir, "be9a59fd807338cb-784.blend", "0 decoded\n");
    text = select_shader(eal, 784, &mode, &owned, &origin);
    assert(text && !strcmp(text, "/* decoded be9a59fd */\n") && mode == 0);
    assert(!strcmp(origin, "decoded firmware shader"));
    free(owned);

    put(dir, "be9a59fd807338cb-784.blend", "0 stand-in\n");
    text = select_shader(eal, 784, &mode, &owned, &origin);
    assert(text == builtin->source && mode == builtin->blend && !owned);
    put(dir, "be9a59fd807338cb-784.blend", "0\n");
    text = select_shader(eal, 784, &mode, &owned, &origin);
    assert(text == builtin->source && !owned);

    /* extract_kanzi_shaders.py writes the
     * firmware's baked blend mode before the origin: the built-in
     * fragment ce74c11e loses to the firmware source and keeps mode 4. */
    const uint64_t layer = UINT64_C(0xce74c11ea0a9292b);
    const struct ShaderTranslation *layer_builtin = find_shader(layer, 680);
    assert(layer_builtin && layer_builtin->blend == 4);
    put(dir, "ce74c11ea0a9292b-680.glsl", "/* firmware ce74c11e */\n");
    put(dir, "ce74c11ea0a9292b-680.blend", "4 decoded\n");
    text = select_shader(layer, 680, &mode, &owned, &origin);
    assert(text && !strcmp(text, "/* firmware ce74c11e */\n") && mode == 4);
    assert(!strcmp(origin, "decoded firmware shader"));
    free(owned);
    put(dir, "ce74c11ea0a9292b-680.blend", "4");
    text = select_shader(layer, 680, &mode, &owned, &origin);
    assert(text == layer_builtin->source && !owned);

    const uint64_t other = UINT64_C(0x0123456789abcdef);
    assert(!find_shader(other, 100));
    put(dir, "0123456789abcdef-100.glsl", "/* stand-in */\n");
    put(dir, "0123456789abcdef-100.blend", "3 stand-in\n");
    text = select_shader(other, 100, &mode, &owned, &origin);
    assert(text && !strcmp(text, "/* stand-in */\n") && mode == 3);
    assert(!strcmp(origin, "firmware source shader"));
    free(owned);

    unsetenv("MHI2_SHADER_CACHE");
    text = select_shader(eal, 784, &mode, &owned, &origin);
    assert(text == builtin->source && !owned);
    assert(!select_shader(other, 100, &mode, &owned, &origin) && !owned);

    const char *names[] = {"be9a59fd807338cb-784.glsl", "be9a59fd807338cb-784.blend",
                           "0123456789abcdef-100.glsl", "0123456789abcdef-100.blend",
                           "ce74c11ea0a9292b-680.glsl", "ce74c11ea0a9292b-680.blend"};
    for (unsigned i = 0; i < 6; i++) {
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        unlink(path);
    }
    rmdir(dir);
    puts("PASS: decoded cache entry > built-in > cache stand-in");
}
