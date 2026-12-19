#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* Small SHA-256 for firmware image checks, shared by the Settings app and the
 * updater partition. Header-only so the 500 KB updater needs no mbedTLS. */

typedef struct {
    uint8_t data[64];
    uint32_t datalen;
    uint64_t bitlen;
    uint32_t state[8];
} FwSha256;

static const uint32_t fw_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

#define FW_SHA_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define FW_SHA_CH(x, y, z) (((x) & (y)) ^ (~(x) & (z)))
#define FW_SHA_MAJ(x, y, z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define FW_SHA_EP0(x) (FW_SHA_ROR(x, 2) ^ FW_SHA_ROR(x, 13) ^ FW_SHA_ROR(x, 22))
#define FW_SHA_EP1(x) (FW_SHA_ROR(x, 6) ^ FW_SHA_ROR(x, 11) ^ FW_SHA_ROR(x, 25))
#define FW_SHA_SIG0(x) (FW_SHA_ROR(x, 7) ^ FW_SHA_ROR(x, 18) ^ ((x) >> 3))
#define FW_SHA_SIG1(x) (FW_SHA_ROR(x, 17) ^ FW_SHA_ROR(x, 19) ^ ((x) >> 10))

static void fw_sha256_init(FwSha256* ctx) {
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
}

static void fw_sha256_transform(FwSha256* ctx, const uint8_t data[64]) {
    uint32_t m[64];
    for(uint32_t i = 0, j = 0; i < 16; i++, j += 4) {
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1] << 16) |
               ((uint32_t)data[j + 2] << 8) | (uint32_t)data[j + 3];
    }
    for(uint32_t i = 16; i < 64; i++) {
        m[i] = FW_SHA_SIG1(m[i - 2]) + m[i - 7] + FW_SHA_SIG0(m[i - 15]) + m[i - 16];
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for(uint32_t i = 0; i < 64; i++) {
        uint32_t t1 = h + FW_SHA_EP1(e) + FW_SHA_CH(e, f, g) + fw_sha256_k[i] + m[i];
        uint32_t t2 = FW_SHA_EP0(a) + FW_SHA_MAJ(a, b, c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void fw_sha256_update(FwSha256* ctx, const uint8_t* data, size_t len) {
    for(size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = data[i];
        if(ctx->datalen == 64) {
            fw_sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void fw_sha256_final(FwSha256* ctx, uint8_t hash[32]) {
    uint32_t i = ctx->datalen;
    if(ctx->datalen < 56) {
        ctx->data[i++] = 0x80;
        while(i < 56) ctx->data[i++] = 0x00;
    } else {
        ctx->data[i++] = 0x80;
        while(i < 64) ctx->data[i++] = 0x00;
        fw_sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56);
    }

    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    ctx->data[63] = (uint8_t)(ctx->bitlen);
    ctx->data[62] = (uint8_t)(ctx->bitlen >> 8);
    ctx->data[61] = (uint8_t)(ctx->bitlen >> 16);
    ctx->data[60] = (uint8_t)(ctx->bitlen >> 24);
    ctx->data[59] = (uint8_t)(ctx->bitlen >> 32);
    ctx->data[58] = (uint8_t)(ctx->bitlen >> 40);
    ctx->data[57] = (uint8_t)(ctx->bitlen >> 48);
    ctx->data[56] = (uint8_t)(ctx->bitlen >> 56);
    fw_sha256_transform(ctx, ctx->data);

    for(i = 0; i < 8; i++) {
        hash[i * 4 + 0] = (uint8_t)((ctx->state[i] >> 24) & 0xff);
        hash[i * 4 + 1] = (uint8_t)((ctx->state[i] >> 16) & 0xff);
        hash[i * 4 + 2] = (uint8_t)((ctx->state[i] >> 8) & 0xff);
        hash[i * 4 + 3] = (uint8_t)(ctx->state[i] & 0xff);
    }
}

static void fw_sha256_hex(const uint8_t hash[32], char out[65]) {
    static const char hex[] = "0123456789abcdef";
    for(size_t i = 0; i < 32; i++) {
        out[i * 2] = hex[(hash[i] >> 4) & 0x0f];
        out[i * 2 + 1] = hex[hash[i] & 0x0f];
    }
    out[64] = '\0';
}
