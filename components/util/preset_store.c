// Named-preset store (see preset_store.h) — lifted verbatim from the Synth #23
// patch code and parameterized on {dir, pfx} so every machine gets save/name/
// recall from one implementation. Files are <dir>/<PFX>NNN.jsn, VFS paths.
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>
#include "fileio.h"
#include "sd_lock.h"
#include "preset_store.h"

#define PS_EXT ".jsn"

static void ps_path(const preset_store_t *ps, const char *id, char *out, size_t n)
{
    snprintf(out, n, "%s/%s%s", ps->dir, id, PS_EXT);
}

// a preset file? -> strip the extension into out and return true
static bool ps_id(const preset_store_t *ps, const char *fname, char *out, size_t n)
{
    int L = (int)strlen(fname), el = (int)strlen(PS_EXT);
    if (L <= el || strcasecmp(fname + L - el, PS_EXT) != 0) return false;
    if (strncasecmp(fname, ps->pfx, strlen(ps->pfx)) != 0) return false;
    int keep = L - el;
    if (keep >= (int)n) keep = (int)n - 1;
    memcpy(out, fname, keep); out[keep] = 0;
    return true;
}

// any preset file in the directory, numbered or NAMED (12-23) -> its stem; a stem too long for an id is skipped
static bool ps_any(const char *fname, char *out, size_t n)
{
    int L = (int)strlen(fname), el = (int)strlen(PS_EXT);
    if (L <= el || strcasecmp(fname + L - el, PS_EXT) != 0) return false;
    if (fname[0] == '.' || L - el >= (int)n) return false;        // (a Mac's ._ sidecars; names over 11 characters)
    memcpy(out, fname, L - el); out[L - el] = 0;
    return preset_store_name_ok(out);      // (only what can be loaded: a hand-copied file with other characters is not offered -- review 12-23)
}

bool preset_store_name_ok(const char *name)
{
    if (!name || !name[0] || name[0] == '.' || strlen(name) > 11) return false;
    for (const char *c = name; *c; c++) {
        const bool ok = (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9')
                     || *c == '.' || *c == '_' || *c == '-' || *c == ' ';
        if (!ok) return false;
    }
    return true;
}

int preset_store_save_as(const preset_store_t *ps, cJSON *state, const char *name)
{
    char *txt = state ? cJSON_Print(state) : NULL;
    if (state) cJSON_Delete(state);
    if (!txt) return -1;
    if (!preset_store_name_ok(name)) { free(txt); return -2; }
    struct stat st;
    sd_lock_take();
    if (stat(ps->dir, &st) != 0) mkdir(ps->dir, 0777);
    sd_lock_give();
    char path[64]; ps_path(ps, name, path, sizeof(path));
    const int wr = writeJSONFile(path, txt);
    free(txt);
    return wr != 0 ? -1 : 0;
}

int preset_store_save(const preset_store_t *ps, cJSON *state, char *id_out, size_t n)
{
    char *txt = state ? cJSON_Print(state) : NULL;
    if (state) cJSON_Delete(state);
    if (!txt) return -1;

    struct stat st;
    int maxn = -1;
    sd_lock_take();
    if (stat(ps->dir, &st) != 0) mkdir(ps->dir, 0777);
    DIR *d = opendir(ps->dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            char id[12];
            if (ps_id(ps, e->d_name, id, sizeof(id))) {
                int k = atoi(id + strlen(ps->pfx));
                if (k > maxn) maxn = k;
            }
        }
        closedir(d);
    }
    sd_lock_give();

    int idx = maxn + 1; if (idx < 0) idx = 0; if (idx > 999) idx = 999;
    char id[16]; snprintf(id, sizeof(id), "%s%03d", ps->pfx, idx);

    char path[64]; ps_path(ps, id, path, sizeof(path));
    int wr = writeJSONFile(path, txt);       // takes sd_lock itself
    free(txt);
    if (wr != 0) return -1;                  // card full / write error: say so (review #20)
    if (id_out) snprintf(id_out, n, "%s", id);
    return 0;
}

int preset_store_delete(const preset_store_t *ps, const char *id)
{
    if (!preset_store_name_ok(id)) return -2;
    char path[64]; ps_path(ps, id, path, sizeof(path));
    sd_lock_take();
    const int r = remove(path);
    sd_lock_give();
    return r == 0 ? 0 : -1;
}

cJSON *preset_store_load(const preset_store_t *ps, const char *id)
{
    // (the id can come straight from the web: kitload / patload. Without this, "../../CONFIG" read another file as a preset -- review 12-23)
    if (!preset_store_name_ok(id)) return NULL;
    char path[64]; ps_path(ps, id, path, sizeof(path));
    sd_lock_take();
    cJSON *root = readJSONFileAsCJSON(path);
    sd_lock_give();
    return root;
}

int preset_store_list(const preset_store_t *ps, char ids[][12], int max)
{
    int n = 0;
    sd_lock_take();
    DIR *d = opendir(ps->dir);
    if (d) {
        struct dirent *e;
        // EVERY file is read and the list kept sorted (descending) as it fills, so with more files than `max` it is
        // the LAST of the order that fall off, not whichever the directory happened to hold past the cap (review 12-23)
        char key[12];
        while ((e = readdir(d)) != NULL) {
            if (!ps_any(e->d_name, key, sizeof(key))) continue;
            if (n == max && (max == 0 || strcasecmp(ids[n - 1], key) >= 0)) continue;     // full, and it sorts after the last kept
            int j = (n < max ? n++ : n - 1) - 1;
            while (j >= 0 && strcasecmp(ids[j], key) < 0) { snprintf(ids[j + 1], 12, "%s", ids[j]); j--; }
            snprintf(ids[j + 1], 12, "%s", key);
        }
        closedir(d);
    }
    sd_lock_give();
    return n;
}
