/*
 * Qualcomm crypto engine, version 5.
 *
 * The guest sets up an operation, starts it, and then moves the data in blocks
 * of 16 bytes, through the data registers or a BAM.  See the "qcom,crypto"
 * driver of Linux for the setup registers.  Modeled are AES in the modes ECB,
 * CBC and CTR, and the hashes SHA-1 and SHA-256.
 *
 * Not modeled: interrupts of the engine itself, results sent through the BAM,
 * and all other algorithms, which end with an error.  The keys of the chip are
 * all zeros: real ones are secret and different in each chip.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/qcom-crypto.h"
#include "migration/vmstate.h"
#include "trace.h"

#define R_DATA_IN               0x010
#define R_DATA_OUT              0x020
#define R_STATUS                0x100
#define R_STATUS2               0x104
#define R_SEG_SIZE              0x110
#define R_GOPROC                0x120
#define R_ENCR_SEG_CFG          0x200
#define R_ENCR_SEG_SIZE         0x204
#define R_ENCR_SEG_START        0x208
#define R_CNTR0                 0x20c
#define R_CNTR3                 0x218
#define R_CNTR_MASK             0x21c
#define R_CNTR_MASK2            0x234
#define R_CNTR_MASK0            0x23c
#define R_AUTH_SEG_CFG          0x300
#define R_AUTH_SEG_SIZE         0x304
#define R_AUTH_SEG_START        0x308
#define R_AUTH_IV0              0x310
#define R_AUTH_IV15             0x34c
#define R_AUTH_NONCE0           0x350
#define R_AUTH_NONCE3           0x35c
#define R_AUTH_BYTECNT0         0x390
#define R_AUTH_BYTECNT1         0x394
#define R_AUTH_BYTECNT3         0x39c
#define R_CONFIG                0x400
#define R_GOPROC_QC_KEY         0x1000
#define R_GOPROC_OEM_KEY        0x2000
#define R_ENCR_KEY0             0x3000
#define R_ENCR_KEY7             0x301c
#define R_AUTH_KEY0             0x3040
#define R_AUTH_KEY15            0x307c

#define STATUS_SW_ERR           BIT(0)
#define STATUS_DONE             BIT(1)
#define STATUS_DIN_RDY          BIT(2)
#define STATUS_DOUT_RDY         BIT(3)
/* The state of the engine in bits 13:10.  Guests only check that it runs. */
#define STATUS_RUNNING          BIT(10)

#define CONFIG_LITTLE_ENDIAN    BIT(9)

#define ENCR_ALG(v)             extract32(v, 0, 3)
#define ENCR_ALG_AES            2
#define ENCR_KEY_SIZE(v)        extract32(v, 3, 3)
#define KEY_SIZE_AES128         0
#define KEY_SIZE_AES256         2
#define ENCR_MODE(v)            extract32(v, 6, 4)
#define ENCR_MODE_ECB           0
#define ENCR_MODE_CBC           1
#define ENCR_MODE_CTR           2
#define ENCR_ENCODE             BIT(10)
#define ENCR_USE_HW_KEY         BIT(14)

#define AUTH_ALG(v)             extract32(v, 0, 3)
#define AUTH_ALG_SHA            1
#define AUTH_MODE(v)            extract32(v, 6, 3)
#define AUTH_MODE_HASH          0
#define AUTH_SIZE(v)            extract32(v, 9, 5)
#define AUTH_SIZE_SHA1          0
#define AUTH_SIZE_SHA256        1
#define AUTH_LAST               BIT(16)

#define GOPROC_GO               BIT(0)
#define GOPROC_RESULTS_DUMP     BIT(2)

#define PIPE_INPUT              0
#define PIPE_OUTPUT             1

/* One block of SHA-1 and SHA-256, as FIPS 180-4 defines them */
static void sha1_block(uint32_t *h, const uint8_t *p)
{
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    uint32_t w[80];

    for (int t = 0; t < 80; t++) {
        uint32_t f, k, sum;

        w[t] = t < 16 ? ldl_be_p(p + t * 4) :
               rol32(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);
        if (t < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999;
        } else if (t < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (t < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        sum = rol32(a, 5) + f + e + k + w[t];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = sum;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static void sha256_block(uint32_t *h, const uint8_t *p)
{
    uint32_t v[8], w[64];

    memcpy(v, h, sizeof(v));
    for (int t = 0; t < 64; t++) {
        uint32_t s0, s1, t1, t2;

        if (t < 16) {
            w[t] = ldl_be_p(p + t * 4);
        } else {
            s0 = ror32(w[t - 15], 7) ^ ror32(w[t - 15], 18) ^ w[t - 15] >> 3;
            s1 = ror32(w[t - 2], 17) ^ ror32(w[t - 2], 19) ^ w[t - 2] >> 10;
            w[t] = s1 + w[t - 7] + s0 + w[t - 16];
        }
        s1 = ror32(v[4], 6) ^ ror32(v[4], 11) ^ ror32(v[4], 25);
        t1 = v[7] + s1 + ((v[4] & v[5]) ^ (~v[4] & v[6])) + sha256_k[t] + w[t];
        s0 = ror32(v[0], 2) ^ ror32(v[0], 13) ^ ror32(v[0], 22);
        t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) {
        h[i] += v[i];
    }
}

static void crypto_hash_block(QcomCryptoState *s)
{
    uint32_t *h = &s->regs[R_AUTH_IV0 / 4];

    if (AUTH_SIZE(s->regs[R_AUTH_SEG_CFG / 4]) == AUTH_SIZE_SHA1) {
        sha1_block(h, s->hash);
    } else {
        sha256_block(h, s->hash);
    }
    s->hash_used = 0;
}

static void crypto_hash_add(QcomCryptoState *s, const uint8_t *p, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        s->hash[s->hash_used++] = p[i];
        if (s->hash_used == sizeof(s->hash)) {
            crypto_hash_block(s);
        }
    }
}

/* Count the bytes, and if the message ends here, add its padding. */
static void crypto_hash_end(QcomCryptoState *s)
{
    uint64_t count = s->regs[R_AUTH_BYTECNT0 / 4] |
                     (uint64_t)s->regs[R_AUTH_BYTECNT1 / 4] << 32;

    count += s->regs[R_AUTH_SEG_SIZE / 4];
    s->regs[R_AUTH_BYTECNT0 / 4] = count;
    s->regs[R_AUTH_BYTECNT1 / 4] = count >> 32;
    if (s->regs[R_AUTH_SEG_CFG / 4] & AUTH_LAST) {
        const uint8_t one = 0x80, zero = 0;
        uint8_t bits[8];

        stq_be_p(bits, count * 8);
        crypto_hash_add(s, &one, 1);
        while (s->hash_used != sizeof(s->hash) - sizeof(bits)) {
            crypto_hash_add(s, &zero, 1);
        }
        crypto_hash_add(s, bits, sizeof(bits));
    }
}

/* Registers of a byte string hold its first byte in their highest one. */
static void crypto_get_bytes(QcomCryptoState *s, uint32_t reg, uint8_t *p,
                             uint32_t len)
{
    for (uint32_t i = 0; i < len; i += 4) {
        stl_be_p(p + i, s->regs[(reg + i) / 4]);
    }
}

static void crypto_xor(uint8_t *p, const uint8_t *q)
{
    for (int i = 0; i < QCOM_CRYPTO_BLOCK_SIZE; i++) {
        p[i] ^= q[i];
    }
}

static void crypto_cipher_block(QcomCryptoState *s, uint8_t *p)
{
    uint32_t cfg = s->regs[R_ENCR_SEG_CFG / 4];
    uint8_t iv[QCOM_CRYPTO_BLOCK_SIZE], block[QCOM_CRYPTO_BLOCK_SIZE];
    const size_t size = sizeof(block);

    crypto_get_bytes(s, R_CNTR0, iv, size);
    memcpy(block, p, size);
    if (ENCR_MODE(cfg) == ENCR_MODE_CTR) {
        AES_encrypt(iv, block, &s->encrypt_key);
        crypto_xor(p, block);
        for (int i = size - 1; i >= 0 && !++iv[i]; i--) {
            /* carry */
        }
    } else if (cfg & ENCR_ENCODE) {
        if (ENCR_MODE(cfg) == ENCR_MODE_CBC) {
            crypto_xor(block, iv);
        }
        AES_encrypt(block, p, &s->encrypt_key);
        memcpy(iv, p, size);
    } else {
        AES_decrypt(block, p, &s->decrypt_key);
        if (ENCR_MODE(cfg) == ENCR_MODE_CBC) {
            crypto_xor(p, iv);
        }
        memcpy(iv, block, size);
    }
    if (ENCR_MODE(cfg) != ENCR_MODE_ECB) {
        for (int i = 0; i < 4; i++) {
            s->regs[R_CNTR0 / 4 + i] = ldl_be_p(iv + i * 4);
        }
    }
}

static uint32_t crypto_segment_end(QcomCryptoState *s, bool auth)
{
    if (auth) {
        return s->regs[R_AUTH_SEG_CFG / 4] ? s->regs[R_AUTH_SEG_START / 4] +
                                             s->regs[R_AUTH_SEG_SIZE / 4] : 0;
    }
    return s->regs[R_ENCR_SEG_CFG / 4] ? s->regs[R_ENCR_SEG_START / 4] +
                                         s->regs[R_ENCR_SEG_SIZE / 4] : 0;
}

static void crypto_check_end(QcomCryptoState *s)
{
    if (!s->done && s->position >= MAX(crypto_segment_end(s, false),
                                       crypto_segment_end(s, true))) {
        if (s->regs[R_AUTH_SEG_CFG / 4]) {
            crypto_hash_end(s);
        }
        s->done = true;
    }
}

/* A block of input is complete. */
static void crypto_block(QcomCryptoState *s)
{
    uint32_t start = s->position;

    s->position += QCOM_CRYPTO_BLOCK_SIZE;
    if (!s->started || s->error ||
        (s->done && start >= s->regs[R_SEG_SIZE / 4])) {
        return;
    }
    if (start < crypto_segment_end(s, true)) {
        crypto_hash_add(s, s->in, MIN(QCOM_CRYPTO_BLOCK_SIZE,
                                      crypto_segment_end(s, true) - start));
    }
    if (s->regs[R_ENCR_SEG_CFG / 4]) {
        memcpy(s->out, s->in, sizeof(s->out));
        if (start < crypto_segment_end(s, false)) {
            crypto_cipher_block(s, s->out);
        }
        s->out_left = QCOM_CRYPTO_BLOCK_SIZE;
    }
    crypto_check_end(s);
}

/* Go on with the transfer through the BAM until a pipe is empty. */
static void crypto_run(QcomCryptoState *s)
{
    bool eot;

    if (!s->bam || s->running) {
        return;
    }
    s->running = true;
    while (s->started && !s->error) {
        uint32_t size = s->regs[R_SEG_SIZE / 4];
        size_t n;

        if (s->out_left) {
            n = qcom_bam_produce(s->bam, PIPE_OUTPUT,
                                 s->out + sizeof(s->out) - s->out_left,
                                 s->out_left, s->position >= size);
            s->out_left -= n;
        } else if (s->position < size) {
            n = qcom_bam_consume(s->bam, PIPE_INPUT, s->in + s->in_used,
                                 sizeof(s->in) - s->in_used, &eot);
            s->in_used += n;
            if (s->in_used == sizeof(s->in)) {
                s->in_used = 0;
                crypto_block(s);
            }
        } else {
            break;
        }
        if (!n) {
            break;
        }
    }
    s->running = false;
}

static void crypto_bam_notify(void *opaque, unsigned pipe)
{
    crypto_run(opaque);
}

static bool crypto_setup_is_known(uint32_t encr, uint32_t auth,
                                  uint32_t encr_start, uint32_t auth_start)
{
    if (encr && (ENCR_ALG(encr) != ENCR_ALG_AES ||
                 ENCR_MODE(encr) > ENCR_MODE_CTR || encr_start ||
                 (ENCR_KEY_SIZE(encr) != KEY_SIZE_AES128 &&
                  ENCR_KEY_SIZE(encr) != KEY_SIZE_AES256))) {
        return false;
    }
    if (auth && (AUTH_ALG(auth) != AUTH_ALG_SHA ||
                 AUTH_MODE(auth) != AUTH_MODE_HASH || auth_start ||
                 AUTH_SIZE(auth) > AUTH_SIZE_SHA256)) {
        return false;
    }
    return encr || auth;
}

static void crypto_set_keys(QcomCryptoState *s)
{
    uint32_t cfg = s->regs[R_ENCR_SEG_CFG / 4];
    bool aes256 = ENCR_KEY_SIZE(cfg) == KEY_SIZE_AES256;
    uint8_t key[32] = {};

    if (!(cfg & ENCR_USE_HW_KEY)) {
        crypto_get_bytes(s, R_ENCR_KEY0, key, sizeof(key));
    }
    AES_set_encrypt_key(key, aes256 ? 256 : 128, &s->encrypt_key);
    AES_set_decrypt_key(key, aes256 ? 256 : 128, &s->decrypt_key);
}

static void crypto_go(QcomCryptoState *s)
{
    uint32_t encr = s->regs[R_ENCR_SEG_CFG / 4];
    uint32_t auth = s->regs[R_AUTH_SEG_CFG / 4];

    trace_qcom_crypto_go(encr, auth, s->regs[R_ENCR_SEG_SIZE / 4],
                         s->regs[R_AUTH_SEG_SIZE / 4]);
    s->started = true;
    s->done = false;
    s->error = false;
    s->position = 0;
    s->in_used = 0;
    s->out_left = 0;
    s->hash_used = 0;
    if (!crypto_setup_is_known(encr, auth, s->regs[R_ENCR_SEG_START / 4],
                               s->regs[R_AUTH_SEG_START / 4])) {
        qemu_log_mask(LOG_UNIMP, "qcom-crypto: cipher setup 0x%08" PRIx32
                      " hash setup 0x%08" PRIx32 "\n", encr, auth);
        s->error = true;
        s->done = true;
        return;
    }
    crypto_set_keys(s);
    crypto_check_end(s);
}

static uint32_t crypto_status(QcomCryptoState *s)
{
    return (s->error ? STATUS_SW_ERR : 0) |
           (s->done ? STATUS_DONE : 0) |
           (s->started && !s->out_left ? STATUS_DIN_RDY : 0) |
           (s->out_left ? STATUS_DOUT_RDY : 0) |
           (s->started ? STATUS_RUNNING : 0);
}

static uint64_t crypto_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomCryptoState *s = opaque;
    bool le = s->regs[R_CONFIG / 4] & CONFIG_LITTLE_ENDIAN;

    switch (addr) {
    case R_DATA_OUT ... R_DATA_OUT + 0xc:
        if (!s->running && s->out_left >= 4) {
            s->out_left -= 4;
        }
        return le ? ldl_le_p(s->out + addr - R_DATA_OUT) :
                    ldl_be_p(s->out + addr - R_DATA_OUT);
    case R_STATUS:
        return crypto_status(s);
    case R_STATUS2:
        return 0;
    case R_ENCR_KEY0 ... R_ENCR_KEY7:
    case R_AUTH_KEY0 ... R_AUTH_KEY15:
        /* Keys are write-only. */
        return 0;
    case R_SEG_SIZE:
    case R_ENCR_SEG_CFG ... R_CNTR_MASK:
    case R_CNTR_MASK2 ... R_CNTR_MASK0:
    case R_AUTH_SEG_CFG ... R_AUTH_SEG_START:
    case R_AUTH_IV0 ... R_AUTH_NONCE3:
    case R_AUTH_BYTECNT0 ... R_AUTH_BYTECNT3:
    case R_CONFIG:
        return s->regs[addr / 4];
    }
    qemu_log_mask(LOG_UNIMP, "qcom-crypto: read 0x%04" HWADDR_PRIx "\n", addr);
    return 0;
}

static void crypto_write(void *opaque, hwaddr addr, uint64_t value,
                         unsigned size)
{
    QcomCryptoState *s = opaque;
    bool le = s->regs[R_CONFIG / 4] & CONFIG_LITTLE_ENDIAN;

    if (s->running) {
        return;
    }
    switch (addr) {
    case R_DATA_IN ... R_DATA_IN + 0xc:
        if (le) {
            stl_le_p(s->in + addr - R_DATA_IN, value);
        } else {
            stl_be_p(s->in + addr - R_DATA_IN, value);
        }
        if (addr == R_DATA_IN + 0xc) {
            crypto_block(s);
        }
        return;
    case R_GOPROC:
    case R_GOPROC_QC_KEY:
    case R_GOPROC_OEM_KEY:
        if (value & GOPROC_RESULTS_DUMP) {
            qemu_log_mask(LOG_UNIMP, "qcom-crypto: results dump\n");
        }
        if (value & GOPROC_GO) {
            crypto_go(s);
            crypto_run(s);
        }
        return;
    case R_STATUS:
    case R_STATUS2:
        return;
    case R_ENCR_SEG_CFG:
    case R_AUTH_SEG_CFG:
        s->started = false;
        s->done = false;
        s->error = false;
        s->out_left = 0;
        break;
    case R_SEG_SIZE:
    case R_ENCR_SEG_SIZE ... R_CNTR_MASK:
    case R_CNTR_MASK2 ... R_CNTR_MASK0:
    case R_AUTH_SEG_SIZE ... R_AUTH_SEG_START:
    case R_AUTH_IV0 ... R_AUTH_NONCE3:
    case R_AUTH_BYTECNT0 ... R_AUTH_BYTECNT3:
    case R_CONFIG:
    case R_ENCR_KEY0 ... R_ENCR_KEY7:
    case R_AUTH_KEY0 ... R_AUTH_KEY15:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-crypto: write 0x%04" HWADDR_PRIx
                      " value 0x%08" PRIx64 "\n", addr, value);
        return;
    }
    s->regs[addr / 4] = value;
}

static const MemoryRegionOps crypto_ops = {
    .read = crypto_read,
    .write = crypto_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void crypto_reset_hold(Object *obj, ResetType type)
{
    QcomCryptoState *s = QCOM_CRYPTO(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->started = false;
    s->done = false;
    s->error = false;
    s->position = 0;
    s->in_used = 0;
    s->out_left = 0;
    s->hash_used = 0;
    s->running = false;
}

static int crypto_post_load(void *opaque, int version_id)
{
    QcomCryptoState *s = opaque;

    if (s->in_used >= QCOM_CRYPTO_BLOCK_SIZE ||
        s->out_left > QCOM_CRYPTO_BLOCK_SIZE ||
        s->hash_used >= QCOM_CRYPTO_HASH_BLOCK) {
        return -EINVAL;
    }
    if (s->started && !s->error) {
        crypto_set_keys(s);
    }
    return 0;
}

static const VMStateDescription vmstate_crypto = {
    .name = TYPE_QCOM_CRYPTO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = crypto_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomCryptoState, QCOM_CRYPTO_MMIO_SIZE / 4),
        VMSTATE_BOOL(started, QcomCryptoState),
        VMSTATE_BOOL(done, QcomCryptoState),
        VMSTATE_BOOL(error, QcomCryptoState),
        VMSTATE_UINT32(position, QcomCryptoState),
        VMSTATE_UINT8_ARRAY(in, QcomCryptoState, QCOM_CRYPTO_BLOCK_SIZE),
        VMSTATE_UINT8_ARRAY(out, QcomCryptoState, QCOM_CRYPTO_BLOCK_SIZE),
        VMSTATE_UINT32(in_used, QcomCryptoState),
        VMSTATE_UINT32(out_left, QcomCryptoState),
        VMSTATE_UINT8_ARRAY(hash, QcomCryptoState, QCOM_CRYPTO_HASH_BLOCK),
        VMSTATE_UINT32(hash_used, QcomCryptoState),
        VMSTATE_END_OF_LIST()
    }
};

static void crypto_instance_init(Object *obj)
{
    QcomCryptoState *s = QCOM_CRYPTO(obj);

    memory_region_init_io(&s->iomem, obj, &crypto_ops, s, TYPE_QCOM_CRYPTO,
                          QCOM_CRYPTO_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void crypto_realize(DeviceState *dev, Error **errp)
{
    QcomCryptoState *s = QCOM_CRYPTO(dev);

    if (s->bam) {
        qcom_bam_set_notify(s->bam, crypto_bam_notify, s);
    }
}

static const Property crypto_properties[] = {
    DEFINE_PROP_LINK("bam", QcomCryptoState, bam, TYPE_QCOM_BAM,
                     QcomBamState *),
};

static void crypto_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = crypto_realize;
    dc->vmsd = &vmstate_crypto;
    device_class_set_props(dc, crypto_properties);
    rc->phases.hold = crypto_reset_hold;
}

static const TypeInfo crypto_types[] = {
    {
        .name = TYPE_QCOM_CRYPTO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomCryptoState),
        .instance_init = crypto_instance_init,
        .class_init = crypto_class_init,
    },
};

DEFINE_TYPES(crypto_types)
