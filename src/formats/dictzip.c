#include "dictzip.h"
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include <glib.h>

#define DZ_MAX_BLOCKS 65536

struct DictZip {
    FILE *f;
    uint32_t chlen;  /* Block size */
    uint32_t chcnt;  /* Number of blocks */
    uint32_t *lens;  /* Compressed lengths */
    uint64_t *offs;  /* Compressed offsets */
    uint64_t first_block_off;
    
    /* Multi-block cache for speed */
    struct {
        uint32_t idx;
        unsigned char *buf;
        size_t len;
        uint64_t last_used;
    } cache[256];
    uint64_t cache_clock;
    GMutex dz_mutex;
};

static uint16_t ru16(const unsigned char *p) { return p[0] | (p[1] << 8); }
static uint32_t ru32(const unsigned char *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

DictZip* dictzip_open(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    unsigned char hdr[10];
    if (fread(hdr, 1, 10, f) != 10) { fclose(f); return NULL; }

    /* Check gzip signature */
    if (hdr[0] != 0x1F || hdr[1] != 0x8B || hdr[2] != 8) { fclose(f); return NULL; }

    uint8_t flags = hdr[3];
    if (!(flags & 0x04)) { fclose(f); return NULL; } /* Must have FEXTRA */

    uint16_t xlen = 0;
    if (fread(&xlen, 2, 1, f) != 1) { fclose(f); return NULL; }

    unsigned char *extra = malloc((size_t)xlen + 1);
    if (!extra) { fclose(f); return NULL; }
    if (fread(extra, 1, xlen, f) != xlen) { free(extra); fclose(f); return NULL; }

    unsigned char *p = extra;
    unsigned char *end = extra + xlen;
    DictZip *dz = NULL;

    while (p + 4 <= end) {
        uint16_t sublen = ru16(p + 2);
        if (p + 4 + sublen > end) break;

        if (p[0] == 'R' && p[1] == 'A') {
            /* DictZip subfield: VER(2), CHLEN(2), CHCNT(2), LENS(2*CHCNT) */
            if (sublen < 6) break;
            
            dz = calloc(1, sizeof(DictZip));
            if (!dz) break;
            dz->f = f;
            dz->chlen = ru16(p + 4 + 2);
            dz->chcnt = ru16(p + 4 + 4);
            
            if (dz->chlen == 0 || sublen < 6 + 2 * dz->chcnt) { free(dz); dz = NULL; break; }
            
            dz->lens = malloc(dz->chcnt * sizeof(uint32_t));
            dz->offs = malloc(dz->chcnt * sizeof(uint64_t));
            if (dz->chcnt > 0 && (!dz->lens || !dz->offs)) {
                free(dz->lens); free(dz->offs); free(dz); dz = NULL; break;
            }
            
            for (uint32_t i = 0; i < dz->chcnt; i++) {
                dz->lens[i] = ru16(p + 4 + 6 + 2 * i);
            }
            for (uint32_t i = 0; i < 256; i++) {
                dz->cache[i].idx = (uint32_t)-1;
                dz->cache[i].buf = NULL;
                dz->cache[i].last_used = 0;
            }
            break;
        }
        p += 4 + sublen;
    }
    free(extra);

    if (!dz) { fclose(f); return NULL; }

    /* Skip other fields to find first block offset */
    if (flags & 0x08) { /* FNAME */
        while (fgetc(f) > 0);
    }
    if (flags & 0x10) { /* FCOMMENT */
        while (fgetc(f) > 0);
    }
    if (flags & 0x02) { /* FHCRC */
        fseek(f, 2, SEEK_CUR);
    }

    dz->first_block_off = ftell(f);
    
    uint64_t off = dz->first_block_off;
    for (uint32_t i = 0; i < dz->chcnt; i++) {
        dz->offs[i] = off;
        off += dz->lens[i];
    }
    g_mutex_init(&dz->dz_mutex);

    return dz;
}

unsigned char* dictzip_read(DictZip *dz, uint64_t offset, uint32_t length, size_t *out_len) {
    if (length == 0) {
        unsigned char *result = malloc(2);
        if (!result) return NULL;
        result[0] = result[1] = '\0';
        *out_len = 0;
        return result;
    }
    g_mutex_lock(&dz->dz_mutex);
    uint32_t start_block = offset / dz->chlen;
    uint32_t end_block = (offset + length - 1) / dz->chlen;
    
    if (end_block >= dz->chcnt) {
        printf("[DZ ERROR] end_block %u >= chcnt %u\n", end_block, dz->chcnt);
        g_mutex_unlock(&dz->dz_mutex);
        return NULL;
    }

    size_t total_buf_size = (size_t)(end_block - start_block + 1) * dz->chlen;
    unsigned char *full_decomp = malloc(total_buf_size);
    if (!full_decomp) {
        printf("[DZ ERROR] Could not allocate full_decomp (%zu bytes)\n", total_buf_size);
        g_mutex_unlock(&dz->dz_mutex);
        return NULL;
    }
    size_t decomp_ptr = 0;

    for (uint32_t i = start_block; i <= end_block; i++) {
        size_t block_decomp_len = 0;
        unsigned char *block_data = NULL;

        int cache_hit = -1;
        for (int j = 0; j < 256; j++) {
            if (dz->cache[j].idx == i && dz->cache[j].buf) {
                cache_hit = j;
                break;
            }
        }

        if (cache_hit >= 0) {
            block_data = dz->cache[cache_hit].buf;
            block_decomp_len = dz->cache[cache_hit].len;
            dz->cache[cache_hit].last_used = ++dz->cache_clock;
        } else {
            if (fseek(dz->f, dz->offs[i], SEEK_SET) != 0) {
                free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
            }
            unsigned char *comp = malloc(dz->lens[i]);
            if (!comp) {
                free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
            }
            if (fread(comp, 1, dz->lens[i], dz->f) != dz->lens[i]) {
                free(comp); free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
            }

            z_stream strm = {0};
            strm.next_in = comp;
            strm.avail_in = dz->lens[i];
            
            size_t block_buf_size = dz->chlen + 4096;
            unsigned char *block_buf = malloc(block_buf_size);
            if (!block_buf) {
                free(comp); free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
            }
            
            strm.next_out = block_buf;
            strm.avail_out = block_buf_size;

            if (inflateInit2(&strm, -15) != Z_OK) {
                free(block_buf); free(comp); free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
            }
            
            int ret = inflate(&strm, Z_SYNC_FLUSH);
            block_decomp_len = block_buf_size - strm.avail_out;
            inflateEnd(&strm);
            free(comp);

            if (ret != Z_STREAM_END && ret != Z_OK) {
                free(block_buf); free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
            }

            /* LRU replacement */
            int target = 0;
            uint64_t oldest = dz->cache[0].last_used;
            for (int j = 1; j < 256; j++) {
                if (dz->cache[j].last_used < oldest) {
                    oldest = dz->cache[j].last_used;
                    target = j;
                }
            }
            
            free(dz->cache[target].buf);
            dz->cache[target].buf = block_buf;
            dz->cache[target].idx = i;
            dz->cache[target].len = block_decomp_len;
            dz->cache[target].last_used = ++dz->cache_clock;
            block_data = block_buf;
        }
        
        if (decomp_ptr + block_decomp_len > total_buf_size) {
            total_buf_size = decomp_ptr + block_decomp_len + dz->chlen;
            unsigned char *grown = realloc(full_decomp, total_buf_size);
            if (!grown) {
                free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
            }
            full_decomp = grown;
        }
        
        memcpy(full_decomp + decomp_ptr, block_data, block_decomp_len);
        decomp_ptr += block_decomp_len;
    }

    uint32_t in_block_off = (uint32_t)(offset % dz->chlen);
    if (in_block_off >= decomp_ptr) {
        free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
    }
    if (length > decomp_ptr - in_block_off) {
        length = (uint32_t)(decomp_ptr - in_block_off); /* short final block */
    }
    unsigned char *result = malloc((size_t)length + 2);
    if (!result) {
        printf("[DZ ERROR] Could not allocate result (%u bytes)\n", length + 2);
        free(full_decomp); g_mutex_unlock(&dz->dz_mutex); return NULL;
    }
    memcpy(result, full_decomp + in_block_off, length);
    result[length] = '\0';
    result[length + 1] = '\0';
    *out_len = length;

    free(full_decomp);
    g_mutex_unlock(&dz->dz_mutex);
    return result;
}

void dictzip_close(DictZip *dz) {
    if (!dz) return;
    if (dz->f) fclose(dz->f);
    free(dz->lens);
    free(dz->offs);
    for (int i = 0; i < 256; i++) free(dz->cache[i].buf);
    g_mutex_clear(&dz->dz_mutex);
    free(dz);
}

uint64_t dictzip_get_uncompressed_size(DictZip *dz) {
    if (!dz || !dz->f) return 0;
    g_mutex_lock(&dz->dz_mutex);
    long current = ftell(dz->f);
    fseek(dz->f, -4, SEEK_END);
    unsigned char buf[4];
    if (fread(buf, 1, 4, dz->f) != 4) {
        fseek(dz->f, current, SEEK_SET);
        g_mutex_unlock(&dz->dz_mutex);
        return 0;
    }
    fseek(dz->f, current, SEEK_SET);
    g_mutex_unlock(&dz->dz_mutex);
    return ru32(buf);
}

uint64_t dictzip_get_capacity(DictZip *dz) {
    return dz ? (uint64_t)dz->chcnt * dz->chlen : 0;
}
