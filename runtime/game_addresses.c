// The supported game versions (ARMS 5.4.0 and 5.5.1, the last update), selected by the main program's build ID
// (game_addresses.h). The RomFS file checks have no file list yet: they accept every file.
#include "game_addresses.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

static const GameAddrs rose_base_addrs = {0};

static const GameVersion versions[] = {
    {"rose_base", "Rose & Camellia base game", "B82C110629D237856A2586A1AC2065C100000000", &rose_base_addrs},
};

const GameAddrs *g_ga;
static const GameVersion *g_version;

static int hexval(char c) { return c <= '9' ? c - '0' : c - 'A' + 10; }

const GameVersion *game_version_by_build_id(const uint8_t id[20]) {
    for (size_t i = 0; i < sizeof versions / sizeof versions[0]; i++) {
        const char *h = versions[i].build_id;
        int k = 0;
        while (k < 20 && id[k] == (uint8_t)(hexval(h[2 * k]) << 4 | hexval(h[2 * k + 1]))) k++;
        if (k == 20) return &versions[i];
    }
    return NULL;
}

// The main program's build ID (0x40 in the file). false: missing or not a program.
static bool read_build_id(const char *path, uint8_t id[20]) {
    uint8_t hdr[0x60];
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool ok = fread(hdr, 1, sizeof hdr, f) == sizeof hdr && !memcmp(hdr, "NSO0", 4);
    fclose(f);
    if (ok) memcpy(id, hdr + 0x40, 20);
    return ok;
}

const GameVersion *game_version_of_main(const char *main_path) {
    uint8_t id[20];
    return read_build_id(main_path, id) ? game_version_by_build_id(id) : NULL;
}

const GameVersion *game_version_of(const char *game_dir) {
    char path[1100];
    snprintf(path, sizeof path, "%s/exefs/main", game_dir);
    return game_version_of_main(path);
}

const char *game_release_label(const char *exefs_dir, char *buf, size_t size) {
    char path[1100];
    snprintf(path, sizeof path, "%s/main", exefs_dir);
    const GameVersion *v = game_version_of_main(path);
    if (!v) return NULL;
    snprintf(buf, size, "%s", v->label);
    return buf;
}

bool game_version_select(const char *game_dir, char *why, size_t why_size) {
    uint8_t id[20];
    char exefs[1100], path[1100];
    snprintf(exefs, sizeof exefs, "%s/exefs", game_dir);
    snprintf(path, sizeof path, "%s/main", exefs);
    if (!read_build_id(path, id)) {
        snprintf(why, why_size, "the game files' exefs/main is missing or unreadable");
        return false;
    }
    const GameVersion *v = game_version_by_build_id(id);
    if (!v) {
        snprintf(why, why_size, "unsupported Rose & Camellia main build ID "
                 "%02X%02X%02X%02X%02X%02X%02X%02X",
                 id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7]);
        return false;
    }
    g_version = v;
    g_ga = v->addrs;
    LOG("[game] version %s (main build ID %.16s)\n", v->label, v->build_id);
    return true;
}

const GameVersion *game_version(void) { return g_version; }

uint64_t game_romfs_bytes(const GameVersion *v) { (void)v; return 0; }
GameRomfsCheck *game_romfs_check_begin(const GameVersion *v) { (void)v; return NULL; }
bool game_romfs_check_file(GameRomfsCheck *c, const char *rel, uint64_t size) { (void)c, (void)rel, (void)size; return true; }
int game_romfs_check_end(GameRomfsCheck *c) { (void)c; return 0; }

uint64_t game_romfs_hash(const char *rel, uint64_t size) {
    char digits[24];
    snprintf(digits, sizeof digits, "%llu", (unsigned long long)size);
    uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a 64 of "<rel>\0<size>"
    for (const unsigned char *p = (const unsigned char *)rel; ; p++) {
        h = (h ^ *p) * 0x100000001b3ull;
        if (!*p) break;
    }
    for (const char *p = digits; *p; p++) h = (h ^ (unsigned char)*p) * 0x100000001b3ull;
    return h;
}

bool game_romfs_exefs_copy(const char *game_dir, const char *rel, uint64_t size) {
    (void)game_dir, (void)rel, (void)size;
    return false;
}
