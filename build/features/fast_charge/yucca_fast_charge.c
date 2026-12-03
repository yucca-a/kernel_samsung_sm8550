// SPDX-License-Identifier: GPL-2.0
/*
 * yucca_fast_charge.c - Universal Samsung S23/S24/S25 fast-charge thermal driver.
 *
 * Dynamically attaches two runtime probes to Samsung's stock sec_battery.ko
 * without modifying vendor_dlkm.img or depending on firmware-specific struct offsets:
 *   1. kretprobe on sec_bat_get_temperature(): smooth cliff-free relief (-4.5 C
 *      plateau, tapering linearly from 46.0 C down to 0 at 58.0 C) across battery,
 *      charger IC (chg_temp), and direct-charger IC (dchg_temp) thermistors.
 *   2. kprobe on sec_bat_store_attrs() for sysfs attribute "lrp": smooth cliff-free
 *      relief (-6.0 C plateau, tapering linearly from 45.0 C down to 0 at 53.0 C)
 *      on SSRM/SDHMS skin LRP updates so 30W-45W PPS Direct Charging stays stable
 *      without D/C <-> S/C fallback oscillation.
 *
 * Strictly bound to YuccaSettings hardware-locked Ed25519 activation:
 *   - Default is UNLOADED / DISABLED (0) at boot: no probes are attached.
 *   - Enabling requires writing a valid device-bound YLIC1-... activation code
 *     to the root-only control node /proc/yucca_fast_charge (0600).
 *   - Writing "0" dynamically unregisters/detaches all probes at runtime.
 */

#ifdef __KERNEL__
#include <linux/atomic.h>
#include <linux/bootconfig.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#endif

#define YUCCA_FC_PROC_NAME       "yucca_fast_charge"
#define YUCCA_FC_TARGET_MOD      "sec_battery"
#define YUCCA_FC_TARGET_SYM      "sec_bat_get_temperature"
#define YUCCA_FC_LRP_SYM         "sec_bat_store_attrs"

/*
 * All temperatures are in tenths of a degree Celsius (Samsung sec_battery convention).
 * Both curves are strictly continuous and monotonic (zero hard cliffs) to eliminate
 * thermal-hysteresis pumping and D/C <-> S/C wattage oscillation.
 *
 * 1) Thermistor curve (bat_temp / chg_temp / dchg_temp):
 *    <= 26.0 C           : unmodified (preserves cold-weather battery protection)
 *    26.0 C .. 30.5 C    : smooth clamp at 26.0 C
 *    30.5 C .. 46.0 C    : -4.5 C relief (e.g. 41.0 C -> 36.5 C)
 *    46.0 C .. 58.0 C    : linear taper from -4.5 C down to 0 C (48.5 C -> 45.0 C)
 *    >= 58.0 C           : unmodified real temperature (hard IC thermal shutdown intact)
 *
 * 2) Skin LRP curve (/sys/class/power_supply/battery/lrp written by SSRM/SDHMS):
 *    <= 26.0 C           : unmodified
 *    26.0 C .. 32.0 C    : smooth clamp at 26.0 C
 *    32.0 C .. 45.0 C    : -6.0 C relief (e.g. 42.5 C -> 36.5 C, sustains 30W+ D/C)
 *    45.0 C .. 53.0 C    : linear taper from -6.0 C down to 0 C (47.0 C -> 42.5 C)
 *    >= 53.0 C           : unmodified real LRP temperature
 */
#define YUCCA_FC_CLAMP_FLOOR     260  /* 26.0 C */
#define YUCCA_FC_TEMP_OFFSET     45   /* -4.5 C thermistor relief */
#define YUCCA_FC_TEMP_TAPER_LO   460  /* 46.0 C: start linear taper */
#define YUCCA_FC_TEMP_TAPER_HI   580  /* 58.0 C: 0 offset (100% real) */

#define YUCCA_FC_LRP_OFFSET      60   /* -6.0 C SSRM LRP relief */
#define YUCCA_FC_LRP_TAPER_LO    450  /* 45.0 C: start linear taper */
#define YUCCA_FC_LRP_TAPER_HI    530  /* 53.0 C: 0 offset (100% real) */

#define YUCCA_FC_HW_DOMAIN       "yucca-hw-v1:"
#define YUCCA_FC_LIC_DOMAIN      "YUCCA-LIC-V1:"
#define YUCCA_FC_CODE_PREFIX     "YLIC1-"
#define YUCCA_FC_SERIAL_LEN      22   /* "Yucca_" + 16 uppercase hex chars */
#define YUCCA_FC_MSG_LEN         (13 + YUCCA_FC_SERIAL_LEN)
#define YUCCA_FC_MAX_CODE_LEN    160
#define YUCCA_FC_KBUF_LEN        256

/* Embedded Ed25519 verifying key (matches YuccaSettings runtime/src/license.rs). */
static const u8 yucca_fc_pubkey[32] = {
	0xed, 0x99, 0x11, 0xaf, 0x8d, 0x37, 0xb1, 0x51,
	0x18, 0x0a, 0xb1, 0x86, 0x31, 0x80, 0x7d, 0xab,
	0x3a, 0xe0, 0x56, 0xd0, 0x42, 0x4a, 0x90, 0xbb,
	0x7a, 0x3e, 0x63, 0xdd, 0xd5, 0x46, 0xab, 0x15,
};

/* ---------- Self-contained SHA-256 (FIPS 180-4) ---------- */

struct yucca_sha256_ctx {
	u32 state[8];
	u64 count;
	u8 buf[64];
};

static const u32 yucca_sha256_k[64] = {
	0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
	0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
	0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
	0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
	0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
	0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
	0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
	0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
	0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
	0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
	0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
	0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
	0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
	0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
	0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
	0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

static inline u32 yucca_rotr32(u32 x, unsigned int n)
{
	return (x >> n) | (x << (32 - n));
}

static inline u32 yucca_be32(const u8 *p)
{
	return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
	       ((u32)p[2] << 8)  | (u32)p[3];
}

static void yucca_sha256_transform(u32 state[8], const u8 block[64], u32 w[64])
{
	u32 a, b, c, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = yucca_be32(block + i * 4);
	for (i = 16; i < 64; i++) {
		u32 s0 = yucca_rotr32(w[i - 15], 7) ^ yucca_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		u32 s1 = yucca_rotr32(w[i - 2], 17) ^ yucca_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	a = state[0]; b = state[1]; c = state[2]; d = state[3];
	e = state[4]; f = state[5]; g = state[6]; h = state[7];

	for (i = 0; i < 64; i++) {
		u32 S1 = yucca_rotr32(e, 6) ^ yucca_rotr32(e, 11) ^ yucca_rotr32(e, 25);
		u32 ch = (e & f) ^ ((~e) & g);
		u32 t1 = h + S1 + ch + yucca_sha256_k[i] + w[i];
		u32 S0 = yucca_rotr32(a, 2) ^ yucca_rotr32(a, 13) ^ yucca_rotr32(a, 22);
		u32 maj = (a & b) ^ (a & c) ^ (b & c);
		u32 t2 = S0 + maj;

		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}

	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void yucca_sha256_init(struct yucca_sha256_ctx *ctx)
{
	ctx->state[0] = 0x6a09e667U; ctx->state[1] = 0xbb67ae85U;
	ctx->state[2] = 0x3c6ef372U; ctx->state[3] = 0xa54ff53aU;
	ctx->state[4] = 0x510e527fU; ctx->state[5] = 0x9b05688cU;
	ctx->state[6] = 0x1f83d9abU; ctx->state[7] = 0x5be0cd19U;
	ctx->count = 0;
}

static void yucca_sha256_update(struct yucca_sha256_ctx *ctx, const u8 *data,
				size_t len, u32 w[64])
{
	size_t idx = (size_t)(ctx->count & 63U);

	ctx->count += len;
	while (len > 0) {
		size_t take = min(len, (size_t)(64U - idx));

		memcpy(ctx->buf + idx, data, take);
		idx += take;
		data += take;
		len -= take;
		if (idx == 64U) {
			yucca_sha256_transform(ctx->state, ctx->buf, w);
			idx = 0;
		}
	}
}

static void yucca_sha256_final(struct yucca_sha256_ctx *ctx, u8 out[32], u32 w[64])
{
	u64 bits = ctx->count * 8ULL;
	size_t idx = (size_t)(ctx->count & 63U);
	int i;

	ctx->buf[idx++] = 0x80;
	if (idx > 56U) {
		memset(ctx->buf + idx, 0, 64U - idx);
		yucca_sha256_transform(ctx->state, ctx->buf, w);
		idx = 0;
	}
	memset(ctx->buf + idx, 0, 56U - idx);
	for (i = 0; i < 8; i++)
		ctx->buf[56 + i] = (u8)(bits >> (56 - 8 * i));
	yucca_sha256_transform(ctx->state, ctx->buf, w);

	for (i = 0; i < 8; i++) {
		out[i * 4 + 0] = (u8)(ctx->state[i] >> 24);
		out[i * 4 + 1] = (u8)(ctx->state[i] >> 16);
		out[i * 4 + 2] = (u8)(ctx->state[i] >> 8);
		out[i * 4 + 3] = (u8)(ctx->state[i]);
	}
}

/* ---------- Self-contained SHA-512 (FIPS 180-4) ---------- */

struct yucca_sha512_ctx {
	u64 state[8];
	u64 count;
	u8 buf[128];
};

static const u64 yucca_sha512_k[80] = {
	0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
	0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
	0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
	0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
	0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
	0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
	0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
	0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
	0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
	0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
	0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
	0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
	0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
	0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
	0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
	0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
	0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
	0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
	0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
	0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static inline u64 yucca_rotr64(u64 x, unsigned int n)
{
	return (x >> n) | (x << (64 - n));
}

static inline u64 yucca_be64(const u8 *p)
{
	return ((u64)yucca_be32(p) << 32) | (u64)yucca_be32(p + 4);
}

static void yucca_sha512_transform(u64 state[8], const u8 block[128], u64 w[80])
{
	u64 a, b, c, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = yucca_be64(block + i * 8);
	for (i = 16; i < 80; i++) {
		u64 s0 = yucca_rotr64(w[i - 15], 1) ^ yucca_rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
		u64 s1 = yucca_rotr64(w[i - 2], 19) ^ yucca_rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	a = state[0]; b = state[1]; c = state[2]; d = state[3];
	e = state[4]; f = state[5]; g = state[6]; h = state[7];

	for (i = 0; i < 80; i++) {
		u64 S1 = yucca_rotr64(e, 14) ^ yucca_rotr64(e, 18) ^ yucca_rotr64(e, 41);
		u64 ch = (e & f) ^ ((~e) & g);
		u64 t1 = h + S1 + ch + yucca_sha512_k[i] + w[i];
		u64 S0 = yucca_rotr64(a, 28) ^ yucca_rotr64(a, 34) ^ yucca_rotr64(a, 39);
		u64 maj = (a & b) ^ (a & c) ^ (b & c);
		u64 t2 = S0 + maj;

		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}

	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void yucca_sha512_init(struct yucca_sha512_ctx *ctx)
{
	ctx->state[0] = 0x6a09e667f3bcc908ULL; ctx->state[1] = 0xbb67ae8584caa73bULL;
	ctx->state[2] = 0x3c6ef372fe94f82bULL; ctx->state[3] = 0xa54ff53a5f1d36f1ULL;
	ctx->state[4] = 0x510e527fade682d1ULL; ctx->state[5] = 0x9b05688c2b3e6c1fULL;
	ctx->state[6] = 0x1f83d9abfb41bd6bULL; ctx->state[7] = 0x5be0cd19137e2179ULL;
	ctx->count = 0;
}

static void yucca_sha512_update(struct yucca_sha512_ctx *ctx, const u8 *data,
				size_t len, u64 w[80])
{
	size_t idx = (size_t)(ctx->count & 127U);

	ctx->count += len;
	while (len > 0) {
		size_t take = min(len, (size_t)(128U - idx));

		memcpy(ctx->buf + idx, data, take);
		idx += take;
		data += take;
		len -= take;
		if (idx == 128U) {
			yucca_sha512_transform(ctx->state, ctx->buf, w);
			idx = 0;
		}
	}
}

static void yucca_sha512_final(struct yucca_sha512_ctx *ctx, u8 out[64], u64 w[80])
{
	u64 bits = ctx->count * 8ULL;
	size_t idx = (size_t)(ctx->count & 127U);
	int i;

	ctx->buf[idx++] = 0x80;
	if (idx > 112U) {
		memset(ctx->buf + idx, 0, 128U - idx);
		yucca_sha512_transform(ctx->state, ctx->buf, w);
		idx = 0;
	}
	memset(ctx->buf + idx, 0, 120U - idx);
	for (i = 0; i < 8; i++)
		ctx->buf[120 + i] = (u8)(bits >> (56 - 8 * i));
	yucca_sha512_transform(ctx->state, ctx->buf, w);

	for (i = 0; i < 8; i++) {
		int j;

		for (j = 0; j < 8; j++)
			out[i * 8 + j] = (u8)(ctx->state[i] >> (56 - 8 * j));
	}
}

/* ---------- Self-contained Ed25519 strict verification (RFC 8032 / TweetNaCl) ---------- */

typedef s64 yucca_gf[16];

struct yucca_ed_pt {
	yucca_gf c[4];
};

static const yucca_gf yucca_gf0 = { 0 };
static const yucca_gf yucca_gf1 = { 1 };
static const yucca_gf yucca_ed_D = {
	0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
	0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203,
};
static const yucca_gf yucca_ed_D2 = {
	0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
	0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406,
};
static const yucca_gf yucca_ed_X = {
	0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
	0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169,
};
static const yucca_gf yucca_ed_Y = {
	0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
	0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
};
static const yucca_gf yucca_ed_I = {
	0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
	0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83,
};
static const u8 yucca_ed_L[32] = {
	0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
	0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
};

/* Heap-allocated workspace keeps kernel stack frame tiny (< 256 bytes). */
struct yucca_fc_verify_ctx {
	char kbuf[YUCCA_FC_KBUF_LEN];
	char clean[YUCCA_FC_MAX_CODE_LEN + 1];
	char soc_serial[64];
	char soc_id[32];
	char serial[YUCCA_FC_SERIAL_LEN + 1];
	u8 msg[YUCCA_FC_MSG_LEN];
	u8 sig[64];
	u8 sha256_out[32];
	u8 h_digest[64];
	u8 h_scalar[32];
	u8 check_r[32];
	struct yucca_sha256_ctx sha256;
	u32 sha256_w[64];
	struct yucca_sha512_ctx sha512;
	u64 sha512_w[80];
	s64 modl_x[64];
	struct yucca_ed_pt p;
	struct yucca_ed_pt q;
	struct yucca_ed_pt tmp_pt;
	yucca_gf add_tmp[9];
	yucca_gf pow_c;
	yucca_gf inv_c;
	yucca_gf unp_tmp[7];
	yucca_gf pack_t;
	yucca_gf pack_m;
	yucca_gf pack_tx;
	yucca_gf pack_ty;
	yucca_gf pack_zi;
	s64 mul_acc[31];
};

static void yucca_set25519(yucca_gf r, const yucca_gf a)
{
	int i;

	for (i = 0; i < 16; i++)
		r[i] = a[i];
}

static void yucca_car25519(yucca_gf o)
{
	int i;

	for (i = 0; i < 16; i++) {
		s64 c;

		o[i] += 65536LL;
		c = o[i] >> 16;
		o[(i + 1) * (i < 15)] += (c - 1) + 37LL * (c - 1) * (i == 15);
		o[i] -= c * 65536LL;
	}
}

static void yucca_sel25519(yucca_gf p, yucca_gf q, int b)
{
	s64 t, c = ~(s64)(b - 1);
	int i;

	for (i = 0; i < 16; i++) {
		t = c & (p[i] ^ q[i]);
		p[i] ^= t;
		q[i] ^= t;
	}
}

static void yucca_pack25519(u8 *o, const yucca_gf n, yucca_gf t, yucca_gf m)
{
	int i, j, b;

	for (i = 0; i < 16; i++)
		t[i] = n[i];
	yucca_car25519(t);
	yucca_car25519(t);
	yucca_car25519(t);
	for (j = 0; j < 2; j++) {
		m[0] = t[0] - 0xffed;
		for (i = 1; i < 15; i++) {
			m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
			m[i - 1] &= 0xffff;
		}
		m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
		b = (int)((m[15] >> 16) & 1);
		m[14] &= 0xffff;
		yucca_sel25519(t, m, 1 - b);
	}
	for (i = 0; i < 16; i++) {
		o[2 * i]     = (u8)(t[i] & 0xff);
		o[2 * i + 1] = (u8)(t[i] >> 8);
	}
}

static int yucca_neq25519(const yucca_gf a, const yucca_gf b,
			  struct yucca_fc_verify_ctx *ctx)
{
	u8 c[32], d[32];
	u32 diff = 0;
	int i;

	yucca_pack25519(c, a, ctx->pack_t, ctx->pack_m);
	yucca_pack25519(d, b, ctx->pack_t, ctx->pack_m);
	for (i = 0; i < 32; i++)
		diff |= (u32)(c[i] ^ d[i]);
	return diff != 0;
}

static u8 yucca_par25519(const yucca_gf a, struct yucca_fc_verify_ctx *ctx)
{
	u8 d[32];

	yucca_pack25519(d, a, ctx->pack_t, ctx->pack_m);
	return d[0] & 1;
}

static void yucca_unpack25519(yucca_gf o, const u8 *n)
{
	int i;

	for (i = 0; i < 16; i++)
		o[i] = (s64)n[2 * i] + ((s64)n[2 * i + 1] << 8);
	o[15] &= 0x7fff;
}

static void yucca_A(yucca_gf o, const yucca_gf a, const yucca_gf b)
{
	int i;

	for (i = 0; i < 16; i++)
		o[i] = a[i] + b[i];
}

static void yucca_Z(yucca_gf o, const yucca_gf a, const yucca_gf b)
{
	int i;

	for (i = 0; i < 16; i++)
		o[i] = a[i] - b[i];
}

static void yucca_M(yucca_gf o, const yucca_gf a, const yucca_gf b, s64 t[31])
{
	int i, j;

	for (i = 0; i < 31; i++)
		t[i] = 0;
	for (i = 0; i < 16; i++)
		for (j = 0; j < 16; j++)
			t[i + j] += a[i] * b[j];
	for (i = 0; i < 15; i++)
		t[i] += 38LL * t[i + 16];
	for (i = 0; i < 16; i++)
		o[i] = t[i];
	yucca_car25519(o);
	yucca_car25519(o);
}

static void yucca_S(yucca_gf o, const yucca_gf a, s64 t[31])
{
	yucca_M(o, a, a, t);
}

static void yucca_inv25519(yucca_gf o, const yucca_gf i,
			   struct yucca_fc_verify_ctx *ctx)
{
	int a;

	yucca_set25519(ctx->inv_c, i);
	for (a = 253; a >= 0; a--) {
		yucca_S(ctx->inv_c, ctx->inv_c, ctx->mul_acc);
		if (a != 2 && a != 4)
			yucca_M(ctx->inv_c, ctx->inv_c, i, ctx->mul_acc);
	}
	yucca_set25519(o, ctx->inv_c);
}

static void yucca_pow2523(yucca_gf o, const yucca_gf i,
			  struct yucca_fc_verify_ctx *ctx)
{
	int a;

	yucca_set25519(ctx->pow_c, i);
	for (a = 250; a >= 0; a--) {
		yucca_S(ctx->pow_c, ctx->pow_c, ctx->mul_acc);
		if (a != 1)
			yucca_M(ctx->pow_c, ctx->pow_c, i, ctx->mul_acc);
	}
	yucca_set25519(o, ctx->pow_c);
}

static void yucca_ed_add(struct yucca_ed_pt *p, const struct yucca_ed_pt *q,
			 struct yucca_fc_verify_ctx *ctx)
{
	s64 *a = ctx->add_tmp[0], *b = ctx->add_tmp[1], *c = ctx->add_tmp[2];
	s64 *d = ctx->add_tmp[3], *t = ctx->add_tmp[4], *e = ctx->add_tmp[5];
	s64 *f = ctx->add_tmp[6], *g = ctx->add_tmp[7], *h = ctx->add_tmp[8];

	yucca_Z(a, p->c[1], p->c[0]);
	yucca_Z(t, q->c[1], q->c[0]);
	yucca_M(a, a, t, ctx->mul_acc);
	yucca_A(b, p->c[0], p->c[1]);
	yucca_A(t, q->c[0], q->c[1]);
	yucca_M(b, b, t, ctx->mul_acc);
	yucca_M(c, p->c[3], q->c[3], ctx->mul_acc);
	yucca_M(c, c, yucca_ed_D2, ctx->mul_acc);
	yucca_M(d, p->c[2], q->c[2], ctx->mul_acc);
	yucca_A(d, d, d);
	yucca_Z(e, b, a);
	yucca_Z(f, d, c);
	yucca_A(g, d, c);
	yucca_A(h, b, a);

	yucca_M(p->c[0], e, f, ctx->mul_acc);
	yucca_M(p->c[1], h, g, ctx->mul_acc);
	yucca_M(p->c[2], g, f, ctx->mul_acc);
	yucca_M(p->c[3], e, h, ctx->mul_acc);
}

static void yucca_ed_cswap(struct yucca_ed_pt *p, struct yucca_ed_pt *q, u8 b)
{
	int i;

	for (i = 0; i < 4; i++)
		yucca_sel25519(p->c[i], q->c[i], b);
}

static void yucca_ed_pack(u8 r[32], const struct yucca_ed_pt *p,
			  struct yucca_fc_verify_ctx *ctx)
{
	yucca_inv25519(ctx->pack_zi, p->c[2], ctx);
	yucca_M(ctx->pack_tx, p->c[0], ctx->pack_zi, ctx->mul_acc);
	yucca_M(ctx->pack_ty, p->c[1], ctx->pack_zi, ctx->mul_acc);
	yucca_pack25519(r, ctx->pack_ty, ctx->pack_t, ctx->pack_m);
	r[31] ^= (u8)(yucca_par25519(ctx->pack_tx, ctx) << 7);
}

static void yucca_ed_scalarmult(struct yucca_ed_pt *p, struct yucca_ed_pt *q,
				const u8 s[32], struct yucca_fc_verify_ctx *ctx)
{
	int i;

	yucca_set25519(p->c[0], yucca_gf0);
	yucca_set25519(p->c[1], yucca_gf1);
	yucca_set25519(p->c[2], yucca_gf1);
	yucca_set25519(p->c[3], yucca_gf0);
	for (i = 255; i >= 0; i--) {
		u8 b = (s[i / 8] >> (i & 7)) & 1;

		yucca_ed_cswap(p, q, b);
		yucca_ed_add(q, p, ctx);
		yucca_ed_add(p, p, ctx);
		yucca_ed_cswap(p, q, b);
	}
}

static void yucca_ed_scalarbase(struct yucca_ed_pt *p, const u8 s[32],
				struct yucca_fc_verify_ctx *ctx)
{
	yucca_set25519(ctx->tmp_pt.c[0], yucca_ed_X);
	yucca_set25519(ctx->tmp_pt.c[1], yucca_ed_Y);
	yucca_set25519(ctx->tmp_pt.c[2], yucca_gf1);
	yucca_M(ctx->tmp_pt.c[3], yucca_ed_X, yucca_ed_Y, ctx->mul_acc);
	yucca_ed_scalarmult(p, &ctx->tmp_pt, s, ctx);
}

static void yucca_ed_modL(u8 r[32], s64 x[64])
{
	s64 carry;
	int i, j;

	for (i = 63; i >= 32; i--) {
		carry = 0;
		for (j = i - 32; j < i - 12; j++) {
			x[j] += carry - 16LL * x[i] * (s64)yucca_ed_L[j - (i - 32)];
			carry = (x[j] + 128) >> 8;
			x[j] -= carry * 256LL;
		}
		x[j] += carry;
		x[i] = 0;
	}
	carry = 0;
	for (j = 0; j < 32; j++) {
		x[j] += carry - (x[31] >> 4) * (s64)yucca_ed_L[j];
		carry = x[j] >> 8;
		x[j] &= 255;
	}
	for (j = 0; j < 32; j++)
		x[j] -= carry * (s64)yucca_ed_L[j];
	for (i = 0; i < 32; i++) {
		x[i + 1] += x[i] >> 8;
		r[i] = (u8)(x[i] & 255);
	}
}

static int yucca_ed_unpackneg(struct yucca_ed_pt *r, const u8 p[32],
			      struct yucca_fc_verify_ctx *ctx)
{
	s64 *t = ctx->unp_tmp[0], *chk = ctx->unp_tmp[1], *num = ctx->unp_tmp[2];
	s64 *den = ctx->unp_tmp[3], *den2 = ctx->unp_tmp[4], *den4 = ctx->unp_tmp[5];
	s64 *den6 = ctx->unp_tmp[6];

	yucca_set25519(r->c[2], yucca_gf1);
	yucca_unpack25519(r->c[1], p);
	yucca_S(num, r->c[1], ctx->mul_acc);
	yucca_M(den, num, yucca_ed_D, ctx->mul_acc);
	yucca_Z(num, num, r->c[2]);
	yucca_A(den, r->c[2], den);

	yucca_S(den2, den, ctx->mul_acc);
	yucca_S(den4, den2, ctx->mul_acc);
	yucca_M(den6, den4, den2, ctx->mul_acc);
	yucca_M(t, den6, num, ctx->mul_acc);
	yucca_M(t, t, den, ctx->mul_acc);

	yucca_pow2523(t, t, ctx);
	yucca_M(t, t, num, ctx->mul_acc);
	yucca_M(t, t, den, ctx->mul_acc);
	yucca_M(t, t, den, ctx->mul_acc);
	yucca_M(r->c[0], t, den, ctx->mul_acc);

	yucca_S(chk, r->c[0], ctx->mul_acc);
	yucca_M(chk, chk, den, ctx->mul_acc);
	if (yucca_neq25519(chk, num, ctx))
		yucca_M(r->c[0], r->c[0], yucca_ed_I, ctx->mul_acc);

	yucca_S(chk, r->c[0], ctx->mul_acc);
	yucca_M(chk, chk, den, ctx->mul_acc);
	if (yucca_neq25519(chk, num, ctx))
		return -1;

	if (yucca_par25519(r->c[0], ctx) == (p[31] >> 7))
		yucca_Z(r->c[0], yucca_gf0, r->c[0]);

	yucca_M(r->c[3], r->c[0], r->c[1], ctx->mul_acc);
	return 0;
}

static bool yucca_ed_scalar_is_canonical(const u8 s[32])
{
	int i;

	for (i = 31; i >= 0; i--) {
		if (s[i] < yucca_ed_L[i])
			return true;
		if (s[i] > yucca_ed_L[i])
			return false;
	}
	return false; /* s == L is non-canonical */
}

static bool yucca_ed25519_verify(const u8 pubkey[32], const u8 *msg, size_t msg_len,
				 const u8 sig[64], struct yucca_fc_verify_ctx *ctx)
{
	u32 diff = 0;
	int i;

	/* Enforce strict canonical S < L (blocks signature malleability). */
	if (!yucca_ed_scalar_is_canonical(sig + 32))
		return false;

	if (yucca_ed_unpackneg(&ctx->q, pubkey, ctx) != 0)
		return false;

	yucca_sha512_init(&ctx->sha512);
	yucca_sha512_update(&ctx->sha512, sig, 32, ctx->sha512_w);
	yucca_sha512_update(&ctx->sha512, pubkey, 32, ctx->sha512_w);
	yucca_sha512_update(&ctx->sha512, msg, msg_len, ctx->sha512_w);
	yucca_sha512_final(&ctx->sha512, ctx->h_digest, ctx->sha512_w);

	for (i = 0; i < 64; i++)
		ctx->modl_x[i] = (s64)ctx->h_digest[i];
	yucca_ed_modL(ctx->h_scalar, ctx->modl_x);

	/* Compute Q = [S]B - [k]A and require exact canonical encoding match to R. */
	yucca_ed_scalarmult(&ctx->p, &ctx->q, ctx->h_scalar, ctx);
	yucca_ed_scalarbase(&ctx->q, sig + 32, ctx);
	yucca_ed_add(&ctx->p, &ctx->q, ctx);
	yucca_ed_pack(ctx->check_r, &ctx->p, ctx);

	for (i = 0; i < 32; i++)
		diff |= (u32)(ctx->check_r[i] ^ sig[i]);
	return diff == 0;
}

/* ---------- Hardware serial & license code decoding ---------- */

static int yucca_b64_val(u8 c)
{
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	if (c >= '0' && c <= '9')
		return c - '0' + 52;
	if (c == '-' || c == '+')
		return 62;
	if (c == '_' || c == '/')
		return 63;
	return -1;
}

static bool yucca_b64url_decode_64(const char *s, size_t len, u8 out[64])
{
	u8 vals[128];
	size_t nvals = 0, out_len = 0, i;

	for (i = 0; i < len; i++) {
		int v;

		if (s[i] == '=')
			continue;
		v = yucca_b64_val((u8)s[i]);
		if (v < 0 || nvals >= sizeof(vals))
			return false;
		vals[nvals++] = (u8)v;
	}

	i = 0;
	while (i + 4 <= nvals) {
		u32 n = ((u32)vals[i] << 18) | ((u32)vals[i + 1] << 12) |
			((u32)vals[i + 2] << 6) | (u32)vals[i + 3];

		if (out_len + 3 > 64)
			return false;
		out[out_len++] = (u8)((n >> 16) & 0xff);
		out[out_len++] = (u8)((n >> 8) & 0xff);
		out[out_len++] = (u8)(n & 0xff);
		i += 4;
	}

	switch (nvals - i) {
	case 0:
		break;
	case 2: {
		u32 n = ((u32)vals[i] << 18) | ((u32)vals[i + 1] << 12);

		if (out_len + 1 > 64)
			return false;
		out[out_len++] = (u8)((n >> 16) & 0xff);
		break;
	}
	case 3: {
		u32 n = ((u32)vals[i] << 18) | ((u32)vals[i + 1] << 12) |
			((u32)vals[i + 2] << 6);

		if (out_len + 2 > 64)
			return false;
		out[out_len++] = (u8)((n >> 16) & 0xff);
		out[out_len++] = (u8)((n >> 8) & 0xff);
		break;
	}
	default:
		return false;
	}

	return out_len == 64;
}

static bool yucca_is_ascii_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

static size_t yucca_trim_inplace(char *buf, size_t len)
{
	size_t start = 0;

	while (start < len && yucca_is_ascii_space(buf[start]))
		start++;
	while (len > start && yucca_is_ascii_space(buf[len - 1]))
		len--;
	if (start > 0 && len > start)
		memmove(buf, buf + start, len - start);
	buf[len - start] = '\0';
	return len - start;
}

static bool yucca_fc_compute_serial(const char *soc_serial, const char *soc_id,
				    const char *em_did,
				    struct yucca_fc_verify_ctx *ctx)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t l1 = strlen(soc_serial);
	size_t l2 = strlen(soc_id);
	size_t l3 = strlen(em_did);
	const u8 sep = '|';
	int i;

	if (l1 == 0 || l2 == 0 || l3 == 0)
		return false;

	yucca_sha256_init(&ctx->sha256);
	yucca_sha256_update(&ctx->sha256, (const u8 *)YUCCA_FC_HW_DOMAIN,
			    sizeof(YUCCA_FC_HW_DOMAIN) - 1, ctx->sha256_w);
	yucca_sha256_update(&ctx->sha256, (const u8 *)soc_serial, l1, ctx->sha256_w);
	yucca_sha256_update(&ctx->sha256, &sep, 1, ctx->sha256_w);
	yucca_sha256_update(&ctx->sha256, (const u8 *)soc_id, l2, ctx->sha256_w);
	yucca_sha256_update(&ctx->sha256, &sep, 1, ctx->sha256_w);
	yucca_sha256_update(&ctx->sha256, (const u8 *)em_did, l3, ctx->sha256_w);
	yucca_sha256_final(&ctx->sha256, ctx->sha256_out, ctx->sha256_w);

	memcpy(ctx->serial, "Yucca_", 6);
	for (i = 0; i < 8; i++) {
		ctx->serial[6 + i * 2]     = hex[(ctx->sha256_out[i] >> 4) & 0x0f];
		ctx->serial[6 + i * 2 + 1] = hex[ctx->sha256_out[i] & 0x0f];
	}
	ctx->serial[YUCCA_FC_SERIAL_LEN] = '\0';
	return true;
}

static bool yucca_fc_verify_code_with_key(const u8 pubkey[32],
					  const char *soc_serial,
					  const char *soc_id,
					  const char *em_did,
					  const char *raw_code, size_t raw_len,
					  struct yucca_fc_verify_ctx *ctx)
{
	size_t clean_len = 0, i;
	const char *payload;
	size_t payload_len;

	for (i = 0; i < raw_len; i++) {
		if (yucca_is_ascii_space(raw_code[i]))
			continue;
		if (clean_len >= YUCCA_FC_MAX_CODE_LEN)
			return false;
		ctx->clean[clean_len++] = raw_code[i];
	}
	ctx->clean[clean_len] = '\0';
	if (clean_len == 0)
		return false;

	payload = ctx->clean;
	payload_len = clean_len;
	if (payload_len >= sizeof(YUCCA_FC_CODE_PREFIX) - 1 &&
	    memcmp(payload, YUCCA_FC_CODE_PREFIX, sizeof(YUCCA_FC_CODE_PREFIX) - 1) == 0) {
		payload += sizeof(YUCCA_FC_CODE_PREFIX) - 1;
		payload_len -= sizeof(YUCCA_FC_CODE_PREFIX) - 1;
	}

	if (!yucca_b64url_decode_64(payload, payload_len, ctx->sig))
		return false;

	if (!yucca_fc_compute_serial(soc_serial, soc_id, em_did, ctx))
		return false;

	memcpy(ctx->msg, YUCCA_FC_LIC_DOMAIN, sizeof(YUCCA_FC_LIC_DOMAIN) - 1);
	memcpy(ctx->msg + sizeof(YUCCA_FC_LIC_DOMAIN) - 1, ctx->serial, YUCCA_FC_SERIAL_LEN);

	return yucca_ed25519_verify(pubkey, ctx->msg, YUCCA_FC_MSG_LEN, ctx->sig, ctx);
}

static bool yucca_fc_parse_cmdline_key(const char *cmdline, const char *key,
				       char *dst, size_t cap)
{
	size_t key_len = strlen(key);
	const char *p = cmdline;

	if (!cmdline || cap == 0)
		return false;

	while (*p) {
		bool in_quotes = false;
		const char *tok_start, *tok_end;

		while (*p && yucca_is_ascii_space(*p))
			p++;
		if (!*p)
			break;
		tok_start = p;
		while (*p && (in_quotes || !yucca_is_ascii_space(*p))) {
			if (*p == '"')
				in_quotes = !in_quotes;
			p++;
		}
		tok_end = p;

		if ((size_t)(tok_end - tok_start) > key_len &&
		    memcmp(tok_start, key, key_len) == 0 &&
		    tok_start[key_len] == '=') {
			const char *val = tok_start + key_len + 1;
			size_t vlen = (size_t)(tok_end - val);
			size_t n;

			if (vlen >= 2 && val[0] == '"' && val[vlen - 1] == '"') {
				val++;
				vlen -= 2;
			}
			n = min(vlen, cap - 1);
			memcpy(dst, val, n);
			dst[n] = '\0';
			return yucca_trim_inplace(dst, n) > 0;
		}
	}
	return false;
}

static int yucca_fc_map_smooth(int temp, int offset, int taper_lo, int taper_hi)
{
	int rel;

	if (temp <= YUCCA_FC_CLAMP_FLOOR || temp >= taper_hi)
		return temp;
	if (temp <= YUCCA_FC_CLAMP_FLOOR + offset)
		return YUCCA_FC_CLAMP_FLOOR;
	if (temp <= taper_lo)
		return temp - offset;

	rel = (offset * (taper_hi - temp)) / (taper_hi - taper_lo);
	return temp - rel;
}

static int yucca_fc_map_therm_temp(int temp)
{
	return yucca_fc_map_smooth(temp, YUCCA_FC_TEMP_OFFSET,
				   YUCCA_FC_TEMP_TAPER_LO, YUCCA_FC_TEMP_TAPER_HI);
}

static int yucca_fc_map_lrp_temp(int temp)
{
	return yucca_fc_map_smooth(temp, YUCCA_FC_LRP_OFFSET,
				   YUCCA_FC_LRP_TAPER_LO, YUCCA_FC_LRP_TAPER_HI);
}

/*
 * Rewrite an in-place mutable sysfs write buffer (owned by kernfs_fop_write_iter)
 * containing an ASCII decimal LRP temperature (tenths of C). Keeps buffer length
 * `count` unchanged so sysfs returns the full byte count to SSRM/SDHMS.
 */
static bool yucca_fc_rewrite_lrp_buf(char *buf, size_t count)
{
	size_t i = 0, digits = 0;
	bool neg = false;
	int val = 0, adj;
	char tmp[16];
	size_t n = 0;

	if (!buf || count == 0 || count > 32)
		return false;

	while (i < count && yucca_is_ascii_space(buf[i]))
		i++;
	if (i < count && (buf[i] == '+' || buf[i] == '-')) {
		neg = (buf[i] == '-');
		i++;
	}
	while (i < count && buf[i] >= '0' && buf[i] <= '9') {
		if (digits >= 6)
			return false;
		val = val * 10 + (buf[i] - '0');
		digits++;
		i++;
	}
	if (digits == 0)
		return false;
	while (i < count && (yucca_is_ascii_space(buf[i]) || buf[i] == '\0'))
		i++;
	if (i != count)
		return false;

	if (neg)
		val = -val;
	if (val <= YUCCA_FC_CLAMP_FLOOR || val >= YUCCA_FC_LRP_TAPER_HI)
		return false;

	adj = yucca_fc_map_lrp_temp(val);
	if (adj == val || adj < 0)
		return false;

	/* Format positive integer adj into tmp without snprintf dependency. */
	{
		char rev[12];
		size_t r = 0;
		int v = adj;

		if (v == 0) {
			rev[r++] = '0';
		} else {
			while (v > 0 && r < sizeof(rev)) {
				rev[r++] = (char)('0' + (v % 10));
				v /= 10;
			}
		}
		while (r > 0)
			tmp[n++] = rev[--r];
	}

	if (n > count)
		return false;

	memcpy(buf, tmp, n);
	if (n < count) {
		buf[n] = '\n';
		if (n + 1 < count)
			memset(buf + n + 1, '\0', count - n - 1);
	}
	return true;
}

#ifdef __KERNEL__

static atomic_t yucca_fc_enabled = ATOMIC_INIT(0);
static char yucca_fc_em_did[64];

static void __init yucca_fc_capture_em_did(void)
{
	if (saved_command_line)
		yucca_fc_parse_cmdline_key(saved_command_line, "androidboot.em.did",
					   yucca_fc_em_did, sizeof(yucca_fc_em_did));

#ifdef CONFIG_BOOT_CONFIG
	{
		const char *val = xbc_find_value("androidboot.em.did", NULL);

		if (val && val[0]) {
			ssize_t n = strscpy(yucca_fc_em_did, val, sizeof(yucca_fc_em_did));

			if (n > 0)
				yucca_trim_inplace(yucca_fc_em_did, (size_t)n);
		}
	}
#endif

#ifdef CONFIG_OF
	if (yucca_fc_em_did[0] == '\0') {
		struct device_node *np = of_find_node_by_path("/firmware/android");

		if (np) {
			const char *val = NULL;

			if (of_property_read_string(np, "em.did", &val) == 0 && val && val[0]) {
				ssize_t n = strscpy(yucca_fc_em_did, val, sizeof(yucca_fc_em_did));

				if (n > 0)
					yucca_trim_inplace(yucca_fc_em_did, (size_t)n);
			}
			of_node_put(np);
		}
	}
#endif
}

static size_t yucca_fc_read_sysfs_trimmed(const char *path, char *buf, size_t cap)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;

	if (cap < 2)
		return 0;
	buf[0] = '\0';

	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return 0;

	n = kernel_read(f, buf, cap - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0) {
		buf[0] = '\0';
		return 0;
	}
	buf[n] = '\0';
	return yucca_trim_inplace(buf, (size_t)n);
}

#ifdef CONFIG_KRETPROBES
static DEFINE_MUTEX(yucca_fc_lock);
static bool yucca_fc_probed;
static bool yucca_fc_lrp_probed;

static int yucca_fc_ret_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	int temp, adj;

	if (!atomic_read(&yucca_fc_enabled))
		return 0;

	temp = (int)regs_return_value(regs);
	adj = yucca_fc_map_therm_temp(temp);
	if (adj == temp)
		return 0;

#ifdef CONFIG_ARM64
	regs->regs[0] = (u64)(s64)adj;
#endif
	return 0;
}

static int yucca_fc_lrp_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
#ifdef CONFIG_ARM64
	const struct device_attribute *attr;
	char *buf;
	size_t count;

	if (!atomic_read(&yucca_fc_enabled))
		return 0;

	attr = (const struct device_attribute *)regs->regs[1];
	if (!attr || !attr->attr.name || strcmp(attr->attr.name, "lrp") != 0)
		return 0;

	buf = (char *)regs->regs[2];
	count = (size_t)regs->regs[3];
	yucca_fc_rewrite_lrp_buf(buf, count);
#endif
	return 0;
}

static struct kretprobe yucca_fc_krp;
static struct kprobe yucca_fc_lrp_kp;

/* Must be called with yucca_fc_lock held. */
static int yucca_fc_attach_locked(void)
{
	int ret = 0;

	if (!yucca_fc_probed) {
		/* Reset kretprobe struct cleanly before every (re-)registration. */
		memset(&yucca_fc_krp, 0, sizeof(yucca_fc_krp));
		yucca_fc_krp.kp.symbol_name = YUCCA_FC_TARGET_SYM;
		yucca_fc_krp.handler = yucca_fc_ret_handler;
		yucca_fc_krp.maxactive = 16;

		ret = register_kretprobe(&yucca_fc_krp);
		if (ret == 0) {
			yucca_fc_probed = true;
			pr_info("yucca_fast_charge: attached kretprobe to %s\n",
				YUCCA_FC_TARGET_SYM);
		} else if (ret != -ENOENT) {
			pr_warn("yucca_fast_charge: kretprobe %s failed (%d)\n",
				YUCCA_FC_TARGET_SYM, ret);
		}
	}

	if (!yucca_fc_lrp_probed) {
		int lrp_ret;

		memset(&yucca_fc_lrp_kp, 0, sizeof(yucca_fc_lrp_kp));
		yucca_fc_lrp_kp.symbol_name = YUCCA_FC_LRP_SYM;
		yucca_fc_lrp_kp.pre_handler = yucca_fc_lrp_pre_handler;

		lrp_ret = register_kprobe(&yucca_fc_lrp_kp);
		if (lrp_ret == 0) {
			yucca_fc_lrp_probed = true;
			pr_info("yucca_fast_charge: attached LRP kprobe to %s\n",
				YUCCA_FC_LRP_SYM);
		} else if (lrp_ret != -ENOENT) {
			pr_warn("yucca_fast_charge: LRP kprobe %s failed (%d)\n",
				YUCCA_FC_LRP_SYM, lrp_ret);
		}
	}
	return ret;
}

/* Must be called with yucca_fc_lock held. */
static void yucca_fc_detach_locked(void)
{
	if (yucca_fc_lrp_probed) {
		unregister_kprobe(&yucca_fc_lrp_kp);
		yucca_fc_lrp_probed = false;
		pr_info("yucca_fast_charge: detached LRP kprobe from %s\n",
			YUCCA_FC_LRP_SYM);
	}
	if (yucca_fc_probed) {
		unregister_kretprobe(&yucca_fc_krp);
		yucca_fc_probed = false;
		pr_info("yucca_fast_charge: detached kretprobe from %s\n",
			YUCCA_FC_TARGET_SYM);
	}
}

static void yucca_fc_attach_fn(struct work_struct *work)
{
	mutex_lock(&yucca_fc_lock);
	if (atomic_read(&yucca_fc_enabled))
		yucca_fc_attach_locked();
	mutex_unlock(&yucca_fc_lock);
}

static DECLARE_WORK(yucca_fc_attach_work, yucca_fc_attach_fn);

static int yucca_fc_module_cb(struct notifier_block *nb,
			      unsigned long action, void *data)
{
	struct module *mod = data;

	if (!mod || strcmp(mod->name, YUCCA_FC_TARGET_MOD) != 0)
		return NOTIFY_DONE;

	if (action == MODULE_STATE_LIVE) {
		if (atomic_read(&yucca_fc_enabled))
			schedule_work(&yucca_fc_attach_work);
	} else if (action == MODULE_STATE_GOING) {
		cancel_work_sync(&yucca_fc_attach_work);
		mutex_lock(&yucca_fc_lock);
		yucca_fc_detach_locked();
		mutex_unlock(&yucca_fc_lock);
	}
	return NOTIFY_OK;
}

static struct notifier_block yucca_fc_nb = {
	.notifier_call = yucca_fc_module_cb,
};
#endif /* CONFIG_KRETPROBES */

static int yucca_fc_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&yucca_fc_enabled));
	return 0;
}

static int yucca_fc_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, yucca_fc_proc_show, NULL);
}

static ssize_t yucca_fc_proc_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct yucca_fc_verify_ctx *ctx;
	size_t len, trimmed_len;
	ssize_t ret = count;

	if (count == 0)
		return 0;
	if (count >= YUCCA_FC_KBUF_LEN)
		return -EACCES;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	len = count;
	if (copy_from_user(ctx->kbuf, ubuf, len)) {
		ret = -EFAULT;
		goto out;
	}
	ctx->kbuf[len] = '\0';
	trimmed_len = yucca_trim_inplace(ctx->kbuf, len);

	/* Writing "0" always unloads/detaches the driver immediately. */
	if (trimmed_len == 1 && ctx->kbuf[0] == '0') {
		atomic_set(&yucca_fc_enabled, 0);
#ifdef CONFIG_KRETPROBES
		cancel_work_sync(&yucca_fc_attach_work);
		mutex_lock(&yucca_fc_lock);
		yucca_fc_detach_locked();
		mutex_unlock(&yucca_fc_lock);
#endif
		pr_info("yucca_fast_charge: enabled=0 (unloaded)\n");
		goto out;
	}

	/* Enabling strictly requires a valid hardware-bound YuccaSettings license. */
	if (yucca_fc_read_sysfs_trimmed("/sys/devices/soc0/serial_number",
					ctx->soc_serial, sizeof(ctx->soc_serial)) == 0 ||
	    yucca_fc_read_sysfs_trimmed("/sys/devices/soc0/soc_id",
					ctx->soc_id, sizeof(ctx->soc_id)) == 0 ||
	    yucca_fc_em_did[0] == '\0') {
		pr_warn("yucca_fast_charge: hardware fingerprint unavailable (soc_serial=%zu soc_id=%zu em_did=%zu)\n",
			strlen(ctx->soc_serial), strlen(ctx->soc_id), strlen(yucca_fc_em_did));
		ret = -EACCES;
		goto out;
	}

	if (!yucca_fc_verify_code_with_key(yucca_fc_pubkey,
					   ctx->soc_serial, ctx->soc_id, yucca_fc_em_did,
					   ctx->kbuf, trimmed_len, ctx)) {
		pr_warn("yucca_fast_charge: rejected activation (valid YuccaSettings hardware license required)\n");
		ret = -EACCES;
		goto out;
	}

	atomic_set(&yucca_fc_enabled, 1);
#ifdef CONFIG_KRETPROBES
	mutex_lock(&yucca_fc_lock);
	yucca_fc_attach_locked();
	mutex_unlock(&yucca_fc_lock);
#endif
	pr_info("yucca_fast_charge: enabled=1 (YuccaSettings hardware license verified)\n");

out:
	memzero_explicit(ctx, sizeof(*ctx));
	kfree(ctx);
	return ret;
}

static const struct proc_ops yucca_fc_proc_ops = {
	.proc_open    = yucca_fc_proc_open,
	.proc_read    = seq_read,
	.proc_write   = yucca_fc_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int __init yucca_fast_charge_init(void)
{
	yucca_fc_capture_em_did();

	if (!proc_create(YUCCA_FC_PROC_NAME, 0600, NULL, &yucca_fc_proc_ops))
		pr_warn("yucca_fast_charge: failed to create /proc/%s\n",
			YUCCA_FC_PROC_NAME);

#ifdef CONFIG_KRETPROBES
	register_module_notifier(&yucca_fc_nb);
#endif
	pr_info("yucca_fast_charge: initialized (default=0, unloaded; Ed25519 hardware license required, smooth therm=-%d.%dC/%d.%dC + lrp=-%d.%dC/%d.%dC)\n",
		YUCCA_FC_TEMP_OFFSET / 10, YUCCA_FC_TEMP_OFFSET % 10,
		YUCCA_FC_TEMP_TAPER_HI / 10, YUCCA_FC_TEMP_TAPER_HI % 10,
		YUCCA_FC_LRP_OFFSET / 10, YUCCA_FC_LRP_OFFSET % 10,
		YUCCA_FC_LRP_TAPER_HI / 10, YUCCA_FC_LRP_TAPER_HI % 10);
	return 0;
}

late_initcall(yucca_fast_charge_init);

#endif /* __KERNEL__ */
