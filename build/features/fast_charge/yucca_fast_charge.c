// SPDX-License-Identifier: GPL-2.0
/*
 * yucca_fast_charge.c - Universal Samsung S23/S24/S25 fast-charge thermal driver (v3.3.1).
 *
 * Full parity with RAM-patch charging unlockers without modifying vendor_dlkm.img:
 *   1. Per-channel kretprobe (entry+ret) on sec_bat_get_temperature():
 *      - Separates BAT/SUB_BAT, WPC, CHG/DCHG IC (including CHG_ADC source=3 where routed),
 *        USB, and BLKT channels cleanly.
 *      - Full Power (mode=2): clamps temps > 29.0 C to 29.0 C (cold <29 C untouched),
 *        holds IC relief flat to 56.0 C before ramping smoothly to 59.0 C.
 *      - Balanced (mode=1): smooth cliff-free relief (-6.0 C BAT/WPC, -8.0 C LRP, -12.0 C IC).
 *      - Independent safety cutoffs: BAT/LRP (user hard_limit, hyst 2.5 C),
 *        CHG/DCHG IC (59.0 C, hyst 5.0 C), USB (47.0 C, hyst 3.0 C, never spoofed),
 *        WPC (min(hard_limit+4.0 C, 52.0 C), hyst 3.0 C).
 *   2. kprobe on sec_bat_store_attrs():
 *      - "lrp": Full Power 29.0 C clamp / Balanced -8.0 C smooth relief + hard_limit.
 *      - "siop_level": zero-polling kernel SIOP 100 lock (1..99 -> 100; 0 untouched).
 *   3. Zero-offset full-chain kprobe on _sec_vote():
 *      - Auto-discovers device DT dc_step_chg_val_iout[0] & chg_float_voltage.
 *      - Wired DCFV (VOTER_DC_STEP_CHARGE) float-voltage unlock (prevents early CV).
 *      - Wired FCC (VOTER_CABLE) unlock across BOTH sec_bat_check_dc_step_charging
 *        and sec_bat_get_charging_current_in_power_list (eliminates 3s drop-back & step dips).
 *      - Single wide-hysteresis IC safety cushion at 57.0 C (82%, recovers <=50.0 C after 60s
 *        dwell ONLY when cap is actively limiting current and battery is below CV, avoiding
 *        pca9481 ADJUST_CC drop-and-ramp dips).
 *      - VOTER_SIOP bypass, Full-mode VOTER_STEP_CHARGE & thermal voter safety net.
 *      - Wireless WPC step/temp voter unlock (VOTER_WPC_CUR / wpc_temp / wpc_step).
 *   4. power_supply notifier for instant unplug detection & cached ibat/vbat telemetry.
 *   5. Optional guarded S25 (6.6+) STWLC89 Qi2 MPP live unlock when enabled.
 *   6. Read-only /proc/yucca_fast_charge_stat telemetry (v3, backward-compatible).
 *
 * Strictly bound to YuccaSettings hardware-locked Ed25519 activation:
 *   - Default is UNLOADED / DISABLED (0) at boot: no probes are attached.
 *   - Enabling requires writing a valid device-bound YLIC1-... activation code
 *     (optionally followed by v2 parameters: mode=1|2 hard_limit=420..480 siop_lock=0|1)
 *     to /proc/yucca_fast_charge (0600).
 *   - Once verified & active, "cfg mode=... hard_limit=... siop_lock=..." hot-updates
 *     parameters without detaching probes; writing "0" detaches all probes immediately.
 */

#ifdef __KERNEL__
#include <linux/atomic.h>
#include <linux/bootconfig.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>
#endif

#define YUCCA_FC_VERSION         3
#define YUCCA_FC_PROC_NAME       "yucca_fast_charge"
#define YUCCA_FC_STAT_PROC_NAME  "yucca_fast_charge_stat"
#define YUCCA_FC_TARGET_MOD      "sec_battery"
#define YUCCA_FC_TARGET_SYM      "sec_bat_get_temperature"
#define YUCCA_FC_LRP_SYM         "sec_bat_store_attrs"
#define YUCCA_FC_VOTE_SYM        "_sec_vote"

/* Samsung enum sec_battery_adc_channel (identical at sec_bat_thm_info+40 on S23/S24/S25). */
#define YUCCA_FC_CH_DCHG         0
#define YUCCA_FC_CH_BAT          2
#define YUCCA_FC_CH_CHG          6
#define YUCCA_FC_CH_WPC          10
#define YUCCA_FC_CH_USB          12
#define YUCCA_FC_CH_SUB_BAT      13
#define YUCCA_FC_CH_BLKT         14

/* Verified struct sec_vote / struct sec_bat_thm_info offsets across S23 5.15, S24 6.1, S25 6.6. */
#define YUCCA_FC_THM_OFF_SOURCE  0
#define YUCCA_FC_THM_OFF_CHANNEL 40
#define YUCCA_FC_THM_SRC_CHG_ADC 3   /* SEC_BAT_THERMAL_SOURCE_CHG_ADC (dchg_thm_info on some builds) */
#define YUCCA_FC_VOTE_OFF_NAME   0
#define YUCCA_FC_VOTE_OFF_NUM    12
#define YUCCA_FC_VOTE_OFF_VNAMES 24

/* Independent thermal trip bitmask flags. */
#define YUCCA_FC_TRIP_BAT        (1U << 0)
#define YUCCA_FC_TRIP_LRP        (1U << 1)
#define YUCCA_FC_TRIP_IC         (1U << 2)
#define YUCCA_FC_TRIP_USB        (1U << 3)
#define YUCCA_FC_TRIP_WPC        (1U << 4)

/* Wired PPS DC step current & float-voltage bounds. */
#define YUCCA_FC_VOTER_CSTEP_FCC 5
#define YUCCA_FC_DC_MIN_CC_MA    2800  /* Below 2.8A is final CV trickle: never lift */
#define YUCCA_FC_DC_45W_DETECT   5800  /* >=5.8A proves 45W PPS capable device+charger */
#define YUCCA_FC_DC_45W_DEFAULT  8800  /* Safe default 45W Step-0 ceiling if no DT cap */
#define YUCCA_FC_DC_MAX_SAFE_MA  9500  /* Hard cap: never exceed 9.5A */
#define YUCCA_FC_DC_FV_MIN_MV    4350
#define YUCCA_FC_DC_FV_MAX_MV    4500
#define YUCCA_FC_DC_FV_DEF_MV    4420  /* S23U/S24U/S25U stock chg_float_voltage */
#define YUCCA_FC_DC_FV_BAL_CAP_MV 4380

/*
 * All temperatures are in tenths of a degree Celsius (Samsung sec_battery convention).
 *
 * Profiles:
 *   - Mode 1 (Balanced):   BAT/WPC -6.0 C, LRP -8.0 C, IC -12.0 C (smooth taper)
 *   - Mode 2 (Full Power): clamp > 29.0 C -> 29.0 C (exact parity with fk-samsung;
 *                          preserves cold-weather < 29.0 C protection)
 *
 * Independent hard thermal safety cutoffs (each clears only after hysteresis):
 *   - BAT & LRP: user hard_limit in [42.0 C, 48.0 C] (default 46.0 C), hyst 2.5 C.
 *   - CHG/DCHG IC: Balanced 59.0 C / Full Power 60.0 C, hyst 5.0 C.
 *   - USB: 47.0 C, hyst 3.0 C (USB thermistor is NEVER spoofed).
 *   - WPC: min(hard_limit + 4.0 C, 52.0 C), hyst 3.0 C.
 */
#define YUCCA_FC_MODE_BALANCED   1
#define YUCCA_FC_MODE_FULL       2

#define YUCCA_FC_CLAMP_FLOOR     260  /* 26.0 C: preserve cold-weather protection */
#define YUCCA_FC_FULL_CLAMP_TEMP 290  /* 29.0 C: Full Power clamp target */
#define YUCCA_FC_BAL_TEMP_OFFSET 60   /* -6.0 C Balanced BAT/WPC relief */
#define YUCCA_FC_BAL_LRP_OFFSET  80   /* -8.0 C Balanced LRP relief */
#define YUCCA_FC_BAL_IC_OFFSET   120  /* -12.0 C Balanced CHG/DCHG IC relief */
#define YUCCA_FC_TEMP_TAPER_HI   580  /* 58.0 C Balanced BAT taper ceiling */
#define YUCCA_FC_IC_HARD_LIMIT_BAL  590 /* 59.0 C Balanced CHG/DCHG IC limit */
#define YUCCA_FC_IC_HARD_LIMIT_FULL 600 /* 60.0 C Full Power CHG/DCHG IC limit (matches fk-samsung) */
#define YUCCA_FC_IC_HYST         50   /* 5.0 C IC recovery hysteresis */
#define YUCCA_FC_IC_CLAMP_HI_BAL  560 /* 56.0 C: flat Balanced IC relief below 56.0 C */
#define YUCCA_FC_IC_CLAMP_HI_FULL 585 /* 58.5 C: flat Full IC relief below 58.5 C */
#define YUCCA_FC_IC_GOV_DOWN_C   570   /* 57.0 C: engage single protective IC current cushion (Balanced) */
#define YUCCA_FC_IC_GOV_UP_C     500   /* 50.0 C: 7.0 C hysteresis recovery, avoid re-engage loop */
#define YUCCA_FC_IC_GOV_EMERG_C  580   /* 58.0 C: bypass dwell hold for emergency step-down */
#define YUCCA_FC_IC_GOV_CAP_PCT  82    /* 82% current (~33% less I^2R IC heat) */
#define YUCCA_FC_IC_GOV_HOLD_MS  60000 /* 60s min dwell to keep charging curve flat */
#define YUCCA_FC_IC_GOV_STEP_MA  200   /* Quantize cushion current to 200mA */
#define YUCCA_FC_IC_GOV_REL_PCT  95    /* Release only when ibat >= 95% of cushion cap */
#define YUCCA_FC_IC_GOV_CV_MV    20    /* Never release within 20 mV of DC float voltage */
#define YUCCA_FC_IBAT_FRESH_MS   60000 /* Cached ibat/vbat freshness window (60s) */

/* Runtime ARM64 DC step-charging table scanner constants. */
#define YUCCA_FC_DC_MAX_AGE      16
#define YUCCA_FC_DC_MAX_STEPS    8
#define YUCCA_FC_DC_SCAN_INSNS   1024
#define YUCCA_FC_DC_SYM          "sec_bat_check_dc_step_charging"

struct yucca_fc_dc_offsets {
	int cable_type;
	int dc_step_idx;
	int dc_step_num;
	int dc_vf_chg;
	int dc_iin_cnt;
	int pdata_age_len;
	int pdata_dc_iout;
	int pdata_dc_vf;
	int pdata_dc_cvol;
	int pdata_dc_csoc;
};
#define YUCCA_FC_USB_HARD_LIMIT  470  /* 47.0 C USB port limit (unspoofed) */
#define YUCCA_FC_USB_HYST        30   /* 3.0 C USB recovery hysteresis */
#define YUCCA_FC_WPC_HARD_BONUS  40   /* +4.0 C WPC coil margin above hard_limit */
#define YUCCA_FC_WPC_HARD_MAX    520  /* 52.0 C WPC coil absolute ceiling */
#define YUCCA_FC_WPC_HYST        30   /* 3.0 C WPC recovery hysteresis */

#define YUCCA_FC_HARD_LIMIT_MIN  420  /* 42.0 C */
#define YUCCA_FC_HARD_LIMIT_MAX  480  /* 48.0 C */
#define YUCCA_FC_HARD_LIMIT_DEF  460  /* 46.0 C */
#define YUCCA_FC_HYST            25   /* 2.5 C hysteresis recovery */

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

struct yucca_fc_cfg {
	int mode;       /* YUCCA_FC_MODE_BALANCED (1) or YUCCA_FC_MODE_FULL (2) */
	int hard_limit; /* tenths of C, clamped to [420, 480] */
	int siop_lock;  /* 0 or 1 */
	int dc_step;    /* 0 or 1: wired PPS DC step current unlock */
	int wpc_step;   /* 0 or 1: wireless WPC step limit unlock */
};

static int yucca_fc_clamp_int(int v, int lo, int hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

static bool yucca_fc_parse_int_slice(const char *s, size_t len, int *out)
{
	size_t i = 0;
	bool neg = false;
	int val = 0;
	size_t digits = 0;

	if (!s || len == 0 || !out)
		return false;
	if (s[i] == '+' || s[i] == '-') {
		neg = (s[i] == '-');
		i++;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		if (digits >= 6)
			return false;
		val = val * 10 + (s[i] - '0');
		digits++;
		i++;
	}
	if (digits == 0 || i != len)
		return false;
	*out = neg ? -val : val;
	return true;
}

static void yucca_fc_parse_cfg_tokens(const char *str, size_t len,
				      struct yucca_fc_cfg *cfg)
{
	size_t i = 0;

	if (!str || !cfg)
		return;
	while (i < len) {
		size_t start, end, eq;
		int val;

		while (i < len && yucca_is_ascii_space(str[i]))
			i++;
		if (i >= len)
			break;
		start = i;
		while (i < len && !yucca_is_ascii_space(str[i]))
			i++;
		end = i;

		eq = start;
		while (eq < end && str[eq] != '=')
			eq++;
		if (eq == start || eq + 1 >= end)
			continue;

		if (!yucca_fc_parse_int_slice(str + eq + 1, end - (eq + 1), &val))
			continue;

		if (eq - start == 4 && memcmp(str + start, "mode", 4) == 0) {
			cfg->mode = (val == YUCCA_FC_MODE_FULL)
				? YUCCA_FC_MODE_FULL
				: YUCCA_FC_MODE_BALANCED;
		} else if (eq - start == 10 && memcmp(str + start, "hard_limit", 10) == 0) {
			cfg->hard_limit = yucca_fc_clamp_int(val,
				YUCCA_FC_HARD_LIMIT_MIN, YUCCA_FC_HARD_LIMIT_MAX);
		} else if (eq - start == 9 && memcmp(str + start, "siop_lock", 9) == 0) {
			cfg->siop_lock = val ? 1 : 0;
		} else if (eq - start == 7 && memcmp(str + start, "dc_step", 7) == 0) {
			cfg->dc_step = val ? 1 : 0;
		} else if (eq - start == 8 && memcmp(str + start, "wpc_step", 8) == 0) {
			cfg->wpc_step = val ? 1 : 0;
		}
	}
}

/*
 * Pure wired PPS DC step-current lift helper for _sec_vote(fcc_vote, event=5, en=1, value, fname).
 * Never touches float-voltage votes (event=30), never lifts final CV trickle (<2800mA),
 * and immediately returns unmodified value when hard thermal limit is tripped.
 */
static int yucca_fc_lift_dc_step_ma_v3(int value_ma, int mode, bool tripped,
				       int dt_peak_ma, int *peak_ma_inout)
{
	int peak = peak_ma_inout ? *peak_ma_inout : 0;
	int target;

	if (value_ma <= 0 || value_ma > YUCCA_FC_DC_MAX_SAFE_MA)
		return value_ma;

	/* Seed with Device-Tree native Step-0 peak so high-SoC plug-ins still unlock */
	if (dt_peak_ma >= YUCCA_FC_DC_MIN_CC_MA && dt_peak_ma <= YUCCA_FC_DC_MAX_SAFE_MA &&
	    peak < dt_peak_ma)
		peak = dt_peak_ma;
	if (value_ma >= YUCCA_FC_DC_45W_DETECT && peak < YUCCA_FC_DC_45W_DEFAULT)
		peak = YUCCA_FC_DC_45W_DEFAULT;
	if (value_ma > peak)
		peak = value_ma;
	if (peak > YUCCA_FC_DC_MAX_SAFE_MA)
		peak = YUCCA_FC_DC_MAX_SAFE_MA;
	if (peak_ma_inout)
		*peak_ma_inout = peak;

	if (tripped || value_ma < YUCCA_FC_DC_MIN_CC_MA || peak <= value_ma)
		return value_ma;

	if (mode == YUCCA_FC_MODE_FULL)
		target = peak;
	else
		target = (peak * 85) / 100;

	return (target > value_ma) ? target : value_ma;
}

/*
 * Single wide-hysteresis IC thermal safety cushion (57.0 C down / 50.0 C up, 60s dwell).
 * Keeps normal 45W charging flat while trimming IC I^2R heat (~33% reduction) before
 * the 59.0 C hard cutoff. Covers Step-0 (e.g. 9340 mA) as well as lifted steps, while
 * never reducing final CV trickle (<2800 mA).
 */
static int yucca_fc_apply_ic_governor_tier_ma(int target_ma, int tier)
{
	int capped;

	if (tier <= 0 || target_ma < YUCCA_FC_DC_MIN_CC_MA)
		return target_ma;

	capped = (target_ma * YUCCA_FC_IC_GOV_CAP_PCT) / 100;
	capped = (capped / YUCCA_FC_IC_GOV_STEP_MA) * YUCCA_FC_IC_GOV_STEP_MA;
	if (capped < YUCCA_FC_DC_MIN_CC_MA)
		capped = YUCCA_FC_DC_MIN_CC_MA;
	return (capped < target_ma) ? capped : target_ma;
}

static int yucca_fc_normalize_psy_ibat_ma(int raw)
{
	if (raw > 20000 || raw < -20000)
		return raw / 1000; /* uA -> mA */
	return raw;
}

static int yucca_fc_normalize_psy_vbat_mv(int raw)
{
	if (raw > 100000)
		return raw / 1000; /* uV -> mV */
	return raw;
}

/*
 * Release gating for the IC cushion: raising FCC back up forces pca9481 through
 * ADJUST_CC (temporary 4.2 A drop). Only allow release when the cushion is actively
 * limiting current (ibat >= 95% of cap), battery is still well below CV float voltage,
 * and cached telemetry is fresh.
 */
static bool yucca_fc_ic_gov_release_eligible(int cap_ma, bool ibat_valid, bool fresh,
					     int ibat_ma, int vbat_mv, int fv_mv)
{
	if (cap_ma <= 0)
		return true; /* cushion is not actually limiting: release is a no-op */
	if (!ibat_valid || !fresh)
		return false;
	if (ibat_ma <= 0 || ibat_ma > YUCCA_FC_DC_MAX_SAFE_MA)
		return false;
	if (fv_mv > 0 && vbat_mv >= fv_mv - YUCCA_FC_IC_GOV_CV_MV)
		return false; /* at/near CV: raising FCC gains nothing, only forces ADJUST_CC */
	return ibat_ma * 100 >= cap_ma * YUCCA_FC_IC_GOV_REL_PCT;
}

static int yucca_fc_lift_dc_fv_mv_v3(int value_mv, int mode, bool tripped, int dt_fv_mv)
{
	int cap_mv, target_mv;

	if (tripped || value_mv < 4000 || value_mv > YUCCA_FC_DC_FV_MAX_MV)
		return value_mv;
	cap_mv = yucca_fc_clamp_int(dt_fv_mv > 0 ? dt_fv_mv : YUCCA_FC_DC_FV_DEF_MV,
				    YUCCA_FC_DC_FV_MIN_MV, YUCCA_FC_DC_FV_MAX_MV);
	target_mv = (mode == YUCCA_FC_MODE_FULL)
		? cap_mv
		: ((cap_mv < YUCCA_FC_DC_FV_BAL_CAP_MV) ? cap_mv : YUCCA_FC_DC_FV_BAL_CAP_MV);
	return (value_mv < target_mv) ? target_mv : value_mv;
}

static unsigned int yucca_fc_update_trip_bit(unsigned int mask, unsigned int bit,
					     int temp, int limit, int hyst)
{
	if (temp >= limit)
		return mask | bit;
	if ((mask & bit) && temp <= limit - hyst)
		return mask & ~bit;
	return mask;
}

static int yucca_fc_wpc_limit(int hard_limit)
{
	int hl = yucca_fc_clamp_int(hard_limit,
				    YUCCA_FC_HARD_LIMIT_MIN, YUCCA_FC_HARD_LIMIT_MAX);
	int lim = hl + YUCCA_FC_WPC_HARD_BONUS;

	return (lim > YUCCA_FC_WPC_HARD_MAX) ? YUCCA_FC_WPC_HARD_MAX : lim;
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

static int yucca_fc_map_bat_v3(int temp, int mode, int hard_limit, bool tripped)
{
	int taper_hi;

	if (tripped || temp <= YUCCA_FC_FULL_CLAMP_TEMP)
		return temp;
	if (mode == YUCCA_FC_MODE_FULL)
		return YUCCA_FC_FULL_CLAMP_TEMP;

	hard_limit = yucca_fc_clamp_int(hard_limit,
		YUCCA_FC_HARD_LIMIT_MIN, YUCCA_FC_HARD_LIMIT_MAX);
	if (temp >= YUCCA_FC_TEMP_TAPER_HI)
		return temp;
	taper_hi = yucca_fc_clamp_int(hard_limit + 100, hard_limit + 40, YUCCA_FC_TEMP_TAPER_HI);
	return yucca_fc_map_smooth(temp, YUCCA_FC_BAL_TEMP_OFFSET, hard_limit, taper_hi);
}

static int yucca_fc_ic_hard_limit(int mode)
{
	return (mode == YUCCA_FC_MODE_FULL)
		? YUCCA_FC_IC_HARD_LIMIT_FULL
		: YUCCA_FC_IC_HARD_LIMIT_BAL;
}

static int yucca_fc_map_ic_v3(int temp, int mode, bool tripped)
{
	int taper_hi = yucca_fc_ic_hard_limit(mode);

	if (tripped || temp <= YUCCA_FC_FULL_CLAMP_TEMP || temp >= taper_hi)
		return temp;
	if (mode == YUCCA_FC_MODE_FULL) {
		if (temp <= YUCCA_FC_IC_CLAMP_HI_FULL)
			return YUCCA_FC_FULL_CLAMP_TEMP;
		return YUCCA_FC_FULL_CLAMP_TEMP +
		       ((temp - YUCCA_FC_IC_CLAMP_HI_FULL) *
			(YUCCA_FC_IC_HARD_LIMIT_FULL - YUCCA_FC_FULL_CLAMP_TEMP)) /
		       (YUCCA_FC_IC_HARD_LIMIT_FULL - YUCCA_FC_IC_CLAMP_HI_FULL);
	}
	return yucca_fc_map_smooth(temp, YUCCA_FC_BAL_IC_OFFSET,
				   YUCCA_FC_IC_CLAMP_HI_BAL, YUCCA_FC_IC_HARD_LIMIT_BAL);
}

/*
 * Dynamic ARM64 instruction scanner for sec_bat_check_dc_step_charging().
 * Extracts struct sec_battery_info & sec_battery_platform_data offsets without
 * relying on hardcoded firmware-specific struct layouts across 5.15/6.1/6.6.
 */
static bool yucca_fc_scan_dc_insns(const u32 *insns, size_t count,
				   struct yucca_fc_dc_offsets *out)
{
	size_t n, idx, k, p2d_cnt = 0;
	u32 bat_mask = 1U << 0;
	u32 p_mask = 0;
	int reg_bat = 0, reg_bat_plus8 = -1;
	int pdata_2d[16];
	int i, j;

	if (!insns || !out || count < 16)
		return false;

	out->cable_type = -1;
	out->dc_step_idx = -1;
	out->dc_step_num = -1;
	out->dc_vf_chg = -1;
	out->dc_iin_cnt = -1;
	out->pdata_age_len = -1;
	out->pdata_dc_iout = -1;
	out->pdata_dc_vf = -1;
	out->pdata_dc_cvol = -1;
	out->pdata_dc_csoc = -1;

	n = min(count, (size_t)YUCCA_FC_DC_SCAN_INSNS);
	for (idx = 9; idx < n; idx++) {
		if (insns[idx] == 0xd503233fU || insns[idx] == 0xd503237fU) {
			n = idx;
			break;
		}
	}

	/* Prologue pass: track battery pointer, battery+8 pre-index, and pdata regs. */
	for (idx = 0; idx < min(n, (size_t)32); idx++) {
		u32 ins = insns[idx];

		if ((ins & 0xffe0ffe0U) == 0xaa0003e0U) {
			u32 rm = (ins >> 16) & 0x1fU;
			u32 rd = ins & 0x1fU;

			if ((bat_mask & (1U << rm)) && rd < 31) {
				bat_mask |= (1U << rd);
				if (rd >= 19 && rd <= 28)
					reg_bat = (int)rd;
			}
		} else if ((ins & 0xfffffc00U) == 0xf8408c00U) {
			u32 rn = (ins >> 5) & 0x1fU;
			u32 rt = ins & 0x1fU;

			if (bat_mask & (1U << rn)) {
				reg_bat_plus8 = (int)rn;
				bat_mask &= ~(1U << rn);
				p_mask |= (1U << rt);
			}
		} else if ((ins & 0xfffffc00U) == 0xf9400400U) {
			u32 rn = (ins >> 5) & 0x1fU;
			u32 rt = ins & 0x1fU;

			if (bat_mask & (1U << rn))
				p_mask |= (1U << rt);
		}
	}

	/* Body pass: extract offsets directly from instruction patterns. */
	for (idx = 0; idx < n; idx++) {
		u32 ins = insns[idx];

		if ((ins & 0xfffffc00U) == 0xf9400400U &&
		    ((ins >> 5) & 0x1fU) == (u32)reg_bat) {
			p_mask |= (1U << (ins & 0x1fU));
			continue;
		}

		/* pdata->age_step = age_data_length + 1 (ldrsw xRt, [xPdata, #imm]) */
		if ((ins & 0xffc00000U) == 0xb9800000U) {
			u32 rn = (ins >> 5) & 0x1fU;
			u32 imm = ((ins >> 10) & 0xfffU) * 4U;

			if ((p_mask & (1U << rn)) && imm >= 0x400U && imm <= 0xd00U &&
			    out->pdata_age_len < 0)
				out->pdata_age_len = (int)imm - 4;
		}

		/* ldr wRt, [xRn, #imm]: fallback age_len, cable_type, dc_step_num */
		if ((ins & 0xffc00000U) == 0xb9400000U) {
			u32 rn = (ins >> 5) & 0x1fU;
			u32 rt = ins & 0x1fU;
			u32 imm = ((ins >> 10) & 0xfffU) * 4U;
			int eff_off = -1;

			if ((p_mask & (1U << rn)) && imm >= 0x400U && imm <= 0xd00U &&
			    out->pdata_age_len < 0) {
				for (k = idx + 1; k < min(n, idx + 5); k++) {
					if ((insns[k] & 0xffffffe0U) == (0x93407c00U | (rt << 5))) {
						out->pdata_age_len = (int)imm - 4;
						break;
					}
				}
			}

			if ((int)rn == reg_bat)
				eff_off = (int)imm;
			else if ((int)rn == reg_bat_plus8 && idx < 48)
				eff_off = (int)imm + 8;

			if (eff_off >= 0x200) {
				for (k = idx + 1; k < min(n, idx + 4); k++) {
					u32 nxt = insns[k];

					if ((nxt & 0xffc003ffU) == (0x7100001fU | (rt << 5)) &&
					    ((nxt >> 10) & 0xfffU) == 0x29U &&
					    out->cable_type < 0) {
						out->cable_type = eff_off;
					}
					if ((nxt & 0xffffffe0U) == (0x51000400U | (rt << 5)) &&
					    eff_off >= 0x800) {
						out->dc_step_num = eff_off;
					}
				}
			}
		}

		/* Step commit block: str wStep, [xBat, #idx], str wzr, [xBat, #iin_cnt], mov w1, #5 */
		if ((ins & 0xffc00000U) == 0xb9000000U) {
			u32 rn = (ins >> 5) & 0x1fU;
			u32 rt = ins & 0x1fU;
			u32 imm = ((ins >> 10) & 0xfffU) * 4U;

			if ((int)rn == reg_bat && rt != 31 && imm >= 0x800U) {
				int has_wzr = -1;
				int iout_cand = -1;
				bool has_mov5 = false;
				size_t lo = (idx >= 4) ? idx - 4 : 0;
				size_t hi = min(n, idx + 16);

				for (k = lo; k < hi; k++) {
					u32 w = insns[k];

					if ((w & 0xffc003ffU) == (0xb900001fU | ((u32)reg_bat << 5))) {
						u32 zoff = ((w >> 10) & 0xfffU) * 4U;

						if (zoff > imm && zoff - imm <= 0x60U)
							has_wzr = (int)zoff;
					}
					if (w == 0x528000a1U)
						has_mov5 = true;
					if ((w & 0xffc00000U) == 0xf9400000U) {
						u32 loff = ((w >> 10) & 0xfffU) * 8U;

						if (loff >= 0x180U && loff <= 0x500U)
							iout_cand = (int)loff;
					}
				}
				if (has_wzr > 0 && has_mov5) {
					out->dc_step_idx = (int)imm;
					out->dc_iin_cnt = has_wzr;
					out->dc_vf_chg = has_wzr - 4;
					if (iout_cand > 0)
						out->pdata_dc_iout = iout_cand;
				}
			}
		}

		/* Collect 2D array pointer loads in pdata (0x180..0x500). */
		if ((ins & 0xffc00000U) == 0xf9400000U) {
			u32 rt = ins & 0x1fU;
			u32 loff = ((ins >> 10) & 0xfffU) * 8U;

			if (loff >= 0x180U && loff <= 0x500U) {
				for (k = idx + 1; k < min(n, idx + 8); k++) {
					u32 w = insns[k];
					u32 op = w & 0xffe0fc00U;

					if ((op == 0xf8607800U || op == 0xf8606800U) &&
					    ((w >> 5) & 0x1fU) == rt) {
						bool seen = false;

						for (i = 0; i < (int)p2d_cnt; i++) {
							if (pdata_2d[i] == (int)loff) {
								seen = true;
								break;
							}
						}
						if (!seen && p2d_cnt < 16)
							pdata_2d[p2d_cnt++] = (int)loff;
						break;
					}
				}
			}
		}
	}

	/* Sort pdata_2d ascending. */
	for (i = 0; i < (int)p2d_cnt; i++) {
		for (j = i + 1; j < (int)p2d_cnt; j++) {
			if (pdata_2d[j] < pdata_2d[i]) {
				int tmp = pdata_2d[i];

				pdata_2d[i] = pdata_2d[j];
				pdata_2d[j] = tmp;
			}
		}
	}

	if (out->pdata_dc_iout > 0) {
		for (i = 0; i < (int)p2d_cnt; i++) {
			if (pdata_2d[i] == out->pdata_dc_iout + 8) {
				out->pdata_dc_vf = out->pdata_dc_iout + 8;
				break;
			}
		}
	}
	if (p2d_cnt >= 2 && out->pdata_dc_iout > 0 &&
	    pdata_2d[0] + 8 < out->pdata_dc_iout) {
		for (i = 1; i < (int)p2d_cnt; i++) {
			if (pdata_2d[i] == pdata_2d[0] + 8) {
				out->pdata_dc_cvol = pdata_2d[0];
				out->pdata_dc_csoc = pdata_2d[0] + 8;
				break;
			}
		}
	}

	return (out->cable_type > 0 &&
		out->dc_step_idx > 0 &&
		out->dc_step_num > 0 &&
		out->dc_vf_chg > 0 &&
		out->dc_iin_cnt > 0 &&
		out->pdata_age_len > 0 &&
		out->pdata_dc_iout > 0);
}

static int yucca_fc_map_lrp_v3(int temp, int mode, int hard_limit, bool tripped)
{
	if (tripped || temp <= YUCCA_FC_FULL_CLAMP_TEMP)
		return temp;
	if (mode == YUCCA_FC_MODE_FULL)
		return YUCCA_FC_FULL_CLAMP_TEMP;
	hard_limit = yucca_fc_clamp_int(hard_limit,
		YUCCA_FC_HARD_LIMIT_MIN, YUCCA_FC_HARD_LIMIT_MAX);
	return yucca_fc_map_smooth(temp, YUCCA_FC_BAL_LRP_OFFSET,
				   hard_limit - 10, hard_limit + 50);
}

static bool yucca_fc_write_uint_inplace(char *buf, size_t count, int v)
{
	char rev[12];
	char tmp[16];
	size_t r = 0, n = 0;

	if (!buf || count == 0 || v < 0)
		return false;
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

static bool yucca_fc_parse_sysfs_int(const char *buf, size_t count, int *out)
{
	size_t i = 0, digits = 0;
	bool neg = false;
	int val = 0;

	if (!buf || count == 0 || count > 32 || !out)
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
	*out = neg ? -val : val;
	return true;
}

/*
 * Rewrite an in-place mutable sysfs write buffer (owned by kernfs_fop_write_iter)
 * containing an ASCII decimal LRP temperature (tenths of C). Keeps buffer length
 * `count` unchanged so sysfs returns the full byte count to SSRM/SDHMS.
 */
static bool yucca_fc_rewrite_lrp_buf_v2(char *buf, size_t count,
					int mode, int hard_limit, bool tripped,
					int *out_real, int *out_adj)
{
	int val = 0, adj;

	if (!yucca_fc_parse_sysfs_int(buf, count, &val))
		return false;
	if (out_real)
		*out_real = val;
	adj = yucca_fc_map_lrp_v3(val, mode, hard_limit, tripped);
	if (out_adj)
		*out_adj = adj;
	if (adj == val || adj < 0)
		return false;
	return yucca_fc_write_uint_inplace(buf, count, adj);
}

/*
 * Rewrite SSRM/SDHMS throttled siop_level writes (1..99) to 100 in-place.
 * Emergency stop (0) and already-full (>=100) writes are left untouched.
 * If caller buffer has only 2 bytes (e.g. "70" without trailing newline),
 * writes "99" so `count` is never exceeded.
 */
static bool yucca_fc_rewrite_siop_buf(char *buf, size_t count)
{
	int val = 0, target;

	if (!yucca_fc_parse_sysfs_int(buf, count, &val))
		return false;
	if (val <= 0 || val >= 100)
		return false;
	target = (count >= 3) ? 100 : 99;
	if (val >= target)
		return false;
	return yucca_fc_write_uint_inplace(buf, count, target);
}

#ifdef __KERNEL__

static atomic_t yucca_fc_enabled = ATOMIC_INIT(0);
static atomic_t yucca_fc_mode = ATOMIC_INIT(YUCCA_FC_MODE_BALANCED);
static atomic_t yucca_fc_hard_limit = ATOMIC_INIT(YUCCA_FC_HARD_LIMIT_DEF);
static atomic_t yucca_fc_siop_lock = ATOMIC_INIT(0);
static atomic_t yucca_fc_dc_step = ATOMIC_INIT(1);
static atomic_t yucca_fc_wpc_step = ATOMIC_INIT(1);
static atomic_t yucca_fc_tripped = ATOMIC_INIT(0);
static atomic_t yucca_fc_trip_mask = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_real_temp = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_adj_temp = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_real_lrp = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_adj_lrp = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_real_chg = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_real_dchg = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_real_usb = ATOMIC_INIT(0);
static atomic_t yucca_fc_last_real_wpc = ATOMIC_INIT(0);
static atomic_t yucca_fc_siop_blocked = ATOMIC_INIT(0);
static atomic_t yucca_fc_dt_dc_peak_ma = ATOMIC_INIT(0);
static atomic_t yucca_fc_dc_peak_ma = ATOMIC_INIT(0);
static atomic_t yucca_fc_dt_dc_fv_mv = ATOMIC_INIT(YUCCA_FC_DC_FV_DEF_MV);
static u32 yucca_fc_dt_dc_steps;
static u32 yucca_fc_dt_age_len;
static u32 yucca_fc_dt_iout_row0[YUCCA_FC_DC_MAX_STEPS];
static bool yucca_fc_dt_iout_row0_valid;
static DEFINE_MUTEX(yucca_fc_dc_ram_lock);
static atomic_t yucca_fc_dc_ram_patched = ATOMIC_INIT(0);
static bool yucca_fc_dc_off_valid;
static struct yucca_fc_dc_offsets yucca_fc_dc_off;
static bool yucca_fc_dc_ram_applied;
static u32 yucca_fc_dc_saved_age;
static u32 yucca_fc_dc_saved_steps;
static u32 yucca_fc_dc_saved_mask;
static u32 yucca_fc_orig_dc_iout[YUCCA_FC_DC_MAX_AGE][YUCCA_FC_DC_MAX_STEPS];
static u32 yucca_fc_orig_dc_vf[YUCCA_FC_DC_MAX_AGE][YUCCA_FC_DC_MAX_STEPS];
static u32 yucca_fc_orig_dc_cvol[YUCCA_FC_DC_MAX_AGE][YUCCA_FC_DC_MAX_STEPS];
static u32 yucca_fc_orig_dc_csoc[YUCCA_FC_DC_MAX_AGE][YUCCA_FC_DC_MAX_STEPS];
static void yucca_fc_dc_ram_sync(bool force_psy_wake);
static void yucca_fc_sync_work_fn(struct work_struct *work)
{
	yucca_fc_dc_ram_sync(true);
}
static DECLARE_WORK(yucca_fc_sync_work, yucca_fc_sync_work_fn);
static atomic_t yucca_fc_charging = ATOMIC_INIT(0);
static atomic_t yucca_fc_dc_active = ATOMIC_INIT(0);
static atomic_t yucca_fc_dc_lifted = ATOMIC_INIT(0);
static atomic_t yucca_fc_dc_fv_lifted = ATOMIC_INIT(0);
static atomic_t yucca_fc_wpc_lifted = ATOMIC_INIT(0);
static atomic_t yucca_fc_ic_gov_tier = ATOMIC_INIT(0);
static atomic_t yucca_fc_ic_gov_has_ts = ATOMIC_INIT(0);
static atomic_long_t yucca_fc_ic_gov_jiffies = ATOMIC_LONG_INIT(0);
static atomic_t yucca_fc_ic_gov_cap_ma = ATOMIC_INIT(0);
static atomic_t yucca_fc_ic_gov_rel_blocked = ATOMIC_INIT(0);
static atomic_t yucca_fc_ibat_ma = ATOMIC_INIT(0);
static atomic_t yucca_fc_vbat_mv = ATOMIC_INIT(0);
static atomic_t yucca_fc_ibat_valid = ATOMIC_INIT(0);
static atomic_long_t yucca_fc_ibat_jiffies = ATOMIC_LONG_INIT(0);
static char yucca_fc_em_did[64];

static void yucca_fc_ic_gov_reset(void)
{
	atomic_set(&yucca_fc_ic_gov_tier, 0);
	atomic_set(&yucca_fc_ic_gov_has_ts, 0);
	atomic_long_set(&yucca_fc_ic_gov_jiffies, 0);
	atomic_set(&yucca_fc_ic_gov_cap_ma, 0);
}

/* Called only from kprobe context: atomics only, never sleeps. */
static bool yucca_fc_ic_gov_release_ok(void)
{
	int cap = atomic_read(&yucca_fc_ic_gov_cap_ma);
	int fv = atomic_read(&yucca_fc_dt_dc_fv_mv);
	bool valid = atomic_read(&yucca_fc_ibat_valid) != 0;
	unsigned long ts = (unsigned long)atomic_long_read(&yucca_fc_ibat_jiffies);
	bool fresh = valid && !time_after(jiffies, ts + msecs_to_jiffies(YUCCA_FC_IBAT_FRESH_MS));

	return yucca_fc_ic_gov_release_eligible(
		cap, valid, fresh,
		atomic_read(&yucca_fc_ibat_ma),
		atomic_read(&yucca_fc_vbat_mv),
		fv);
}

static int yucca_fc_ic_gov_update(int real_ic)
{
	int tier = atomic_read(&yucca_fc_ic_gov_tier) ? 1 : 0;
	int next = tier;
	unsigned long now;
	bool emergency;

	if (tier == 0 && real_ic >= YUCCA_FC_IC_GOV_DOWN_C)
		next = 1;
	else if (tier == 1 && real_ic <= YUCCA_FC_IC_GOV_UP_C)
		next = 0;

	if (next == tier)
		return tier;

	now = jiffies;
	emergency = (next > tier && real_ic >= YUCCA_FC_IC_GOV_EMERG_C);
	if (!emergency && atomic_read(&yucca_fc_ic_gov_has_ts)) {
		unsigned long prev = (unsigned long)atomic_long_read(&yucca_fc_ic_gov_jiffies);

		if (time_before(now, prev + msecs_to_jiffies(YUCCA_FC_IC_GOV_HOLD_MS)))
			return tier;
	}

	if (next < tier && !yucca_fc_ic_gov_release_ok()) {
		atomic_inc(&yucca_fc_ic_gov_rel_blocked);
		return tier;
	}

	atomic_set(&yucca_fc_ic_gov_tier, next);
	atomic_long_set(&yucca_fc_ic_gov_jiffies, (long)now);
	atomic_set(&yucca_fc_ic_gov_has_ts, 1);
	if (next == 0)
		atomic_set(&yucca_fc_ic_gov_cap_ma, 0);
	return next;
}

static bool yucca_fc_trip_update(unsigned int bit, int temp, int limit, int hyst)
{
	unsigned int old, next;

	do {
		old = (unsigned int)atomic_read(&yucca_fc_trip_mask);
		next = yucca_fc_update_trip_bit(old, bit, temp, limit, hyst);
	} while ((unsigned int)atomic_cmpxchg(&yucca_fc_trip_mask, (int)old, (int)next) != old);

	atomic_set(&yucca_fc_tripped, next ? 1 : 0);
	return next != 0;
}

static void yucca_fc_seed_charging_state(void)
{
	struct power_supply *psy;
	union power_supply_propval val = {0};

	psy = power_supply_get_by_name("battery");
	if (!psy) {
		atomic_set(&yucca_fc_charging, 1);
		return;
	}
	if (power_supply_get_property(psy, POWER_SUPPLY_PROP_STATUS, &val) == 0) {
		bool chg = (val.intval == POWER_SUPPLY_STATUS_CHARGING);

		atomic_set(&yucca_fc_charging, chg ? 1 : 0);
		if (chg) {
			union power_supply_propval iv = {0}, vv = {0};

			if (power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &iv) == 0 &&
			    power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &vv) == 0) {
				atomic_set(&yucca_fc_ibat_ma,
					   yucca_fc_normalize_psy_ibat_ma(iv.intval));
				atomic_set(&yucca_fc_vbat_mv,
					   yucca_fc_normalize_psy_vbat_mv(vv.intval));
				atomic_long_set(&yucca_fc_ibat_jiffies, (long)jiffies);
				atomic_set(&yucca_fc_ibat_valid, 1);
			}
		} else {
			atomic_set(&yucca_fc_ibat_valid, 0);
			atomic_set(&yucca_fc_dc_active, 0);
			yucca_fc_ic_gov_reset();
		}
	} else {
		atomic_set(&yucca_fc_charging, 1);
	}
	power_supply_put(psy);
}

static void yucca_fc_psy_work_fn(struct work_struct *work)
{
	if (!atomic_read(&yucca_fc_enabled))
		return;
	yucca_fc_seed_charging_state();
}

static DECLARE_WORK(yucca_fc_psy_work, yucca_fc_psy_work_fn);

static int yucca_fc_psy_cb(struct notifier_block *nb,
			   unsigned long event, void *ptr)
{
	struct power_supply *psy = ptr;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc || !psy->desc->name)
		return NOTIFY_OK;
	if (!atomic_read(&yucca_fc_enabled))
		return NOTIFY_OK;
	if (strcmp(psy->desc->name, "battery") == 0)
		schedule_work(&yucca_fc_psy_work);
	return NOTIFY_OK;
}

static struct notifier_block yucca_fc_psy_nb = {
	.notifier_call = yucca_fc_psy_cb,
};

static void __init yucca_fc_capture_dt_caps(void)
{
#ifdef CONFIG_OF
	struct device_node *np = of_find_node_by_name(NULL, "battery");
	u32 val = 0;
	int iout_len = 0;

	if (!np)
		return;

	if (of_property_read_u32_index(np, "battery,dc_step_chg_val_iout", 0, &val) == 0 &&
	    val >= YUCCA_FC_DC_MIN_CC_MA && val <= YUCCA_FC_DC_MAX_SAFE_MA) {
		atomic_set(&yucca_fc_dt_dc_peak_ma, (int)val);
		atomic_set(&yucca_fc_dc_peak_ma, (int)val);
	}

	if (of_property_read_u32(np, "battery,dc_step_chg_step", &val) == 0 &&
	    val >= 2 && val <= YUCCA_FC_DC_MAX_STEPS) {
		yucca_fc_dt_dc_steps = val;
	}

	if (yucca_fc_dt_dc_steps >= 2 &&
	    of_get_property(np, "battery,dc_step_chg_val_iout", &iout_len) &&
	    iout_len >= (int)(yucca_fc_dt_dc_steps * 4)) {
		u32 i;
		bool ok = true;
		int elems = iout_len / 4;

		for (i = 0; i < yucca_fc_dt_dc_steps; i++) {
			if (of_property_read_u32_index(np, "battery,dc_step_chg_val_iout",
						       i, &yucca_fc_dt_iout_row0[i]) != 0) {
				ok = false;
				break;
			}
		}
		yucca_fc_dt_iout_row0_valid = ok;
		if (elems > 0 && (elems % (int)yucca_fc_dt_dc_steps) == 0) {
			u32 age = (u32)(elems / (int)yucca_fc_dt_dc_steps);

			if (age >= 1 && age <= YUCCA_FC_DC_MAX_AGE)
				yucca_fc_dt_age_len = age;
		}
	}

	if (of_property_read_u32(np, "battery,chg_float_voltage", &val) == 0 &&
	    val >= YUCCA_FC_DC_FV_MIN_MV && val <= YUCCA_FC_DC_FV_MAX_MV) {
		atomic_set(&yucca_fc_dt_dc_fv_mv, (int)val);
	} else {
		int len = 0, i;

		if (of_get_property(np, "battery,dc_step_chg_val_vfloat", &len) && len >= 4) {
			u32 max_fv = 0;
			int n = len / 4;

			for (i = 0; i < n; i++) {
				if (of_property_read_u32_index(np, "battery,dc_step_chg_val_vfloat",
							       i, &val) == 0 &&
				    val >= 4300 && val <= YUCCA_FC_DC_FV_MAX_MV && val > max_fv) {
					max_fv = val;
				}
			}
			if (max_fv >= YUCCA_FC_DC_FV_MIN_MV)
				atomic_set(&yucca_fc_dt_dc_fv_mv, (int)max_fv);
		}
	}

	of_node_put(np);
	pr_info("yucca_fast_charge: DT caps dc_peak_ma=%d dc_fv_mv=%d dc_steps=%u age_len=%u row0_ok=%d\n",
		atomic_read(&yucca_fc_dt_dc_peak_ma),
		atomic_read(&yucca_fc_dt_dc_fv_mv),
		yucca_fc_dt_dc_steps, yucca_fc_dt_age_len,
		yucca_fc_dt_iout_row0_valid ? 1 : 0);
#endif
}

static bool yucca_fc_resolve_dc_offsets_locked(void)
{
#if defined(CONFIG_KRETPROBES) && defined(CONFIG_ARM64)
	struct kprobe kp;
	void *addr;
	u32 *buf;
	size_t total = 0;
	bool ok;

	if (yucca_fc_dc_off_valid)
		return true;

	memset(&kp, 0, sizeof(kp));
	kp.symbol_name = YUCCA_FC_DC_SYM;
	if (register_kprobe(&kp) != 0)
		return false;
	addr = kp.addr;
	unregister_kprobe(&kp);
	if (!addr || IS_ERR(addr))
		return false;

	buf = kmalloc_array(YUCCA_FC_DC_SCAN_INSNS, sizeof(u32), GFP_KERNEL);
	if (!buf)
		return false;

	while (total < YUCCA_FC_DC_SCAN_INSNS) {
		size_t chunk = min((size_t)32, (size_t)(YUCCA_FC_DC_SCAN_INSNS - total));
		size_t i;
		bool hit_next_fn = false;

		if (copy_from_kernel_nofault(buf + total,
					     (const char *)addr + total * sizeof(u32),
					     chunk * sizeof(u32)) != 0)
			break;
		for (i = 0; i < chunk; i++) {
			size_t idx = total + i;

			if (idx > 8 &&
			    (buf[idx] == 0xd503233fU || buf[idx] == 0xd503237fU)) {
				total = idx;
				hit_next_fn = true;
				break;
			}
		}
		if (hit_next_fn)
			break;
		total += chunk;
	}

	ok = yucca_fc_scan_dc_insns(buf, total, &yucca_fc_dc_off);
	kfree(buf);
	if (!ok) {
		pr_warn("yucca_fast_charge: DC offset scan failed (insns=%zu)\n", total);
		return false;
	}

	yucca_fc_dc_off_valid = true;
	pr_info("yucca_fast_charge: DC offsets cable=0x%x idx=0x%x num=0x%x vf_chg=0x%x iin_cnt=0x%x age=0x%x iout=0x%x vf=0x%x cvol=0x%x csoc=0x%x\n",
		yucca_fc_dc_off.cable_type, yucca_fc_dc_off.dc_step_idx,
		yucca_fc_dc_off.dc_step_num, yucca_fc_dc_off.dc_vf_chg,
		yucca_fc_dc_off.dc_iin_cnt, yucca_fc_dc_off.pdata_age_len,
		yucca_fc_dc_off.pdata_dc_iout, yucca_fc_dc_off.pdata_dc_vf,
		yucca_fc_dc_off.pdata_dc_cvol, yucca_fc_dc_off.pdata_dc_csoc);
	return true;
#else
	return false;
#endif
}

static bool yucca_fc_validate_2d_rows(void *pdata, int off, u32 age_len, u32 ***out_tbl)
{
	u32 **tbl = NULL;
	u32 r;

	if (off <= 0)
		return false;
	if (copy_from_kernel_nofault(&tbl, (char *)pdata + off, sizeof(tbl)) != 0 ||
	    !tbl || IS_ERR(tbl))
		return false;
	for (r = 0; r < age_len; r++) {
		u32 *row = NULL;

		if (copy_from_kernel_nofault(&row, tbl + r, sizeof(row)) != 0 ||
		    !row || IS_ERR(row))
			return false;
	}
	*out_tbl = tbl;
	return true;
}

static void yucca_fc_trigger_wired_reeval(void *battery,
					  const struct yucca_fc_dc_offsets *off)
{
	u32 cable = 0;

	if (copy_from_kernel_nofault(&cable, (char *)battery + off->cable_type,
				     sizeof(cable)) != 0)
		return;
	if (cable == 0x26 || cable == 0x29 || cable == 0x13 ||
	    cable == 0x03 || cable == 0x16) {
		*(s32 *)((char *)battery + off->dc_step_idx) = -1;
		*(u8 *)((char *)battery + off->dc_vf_chg) = 0;
		*(u32 *)((char *)battery + off->dc_iin_cnt) = 0;
	}
}

static void yucca_fc_dc_ram_sync(bool force_psy_wake)
{
	struct power_supply *psy = NULL;
	void *battery = NULL, *pdata = NULL;
	bool want, did_change = false;
	u32 dc_step = 0, age_len = 0, r, c;
	s32 cur_idx = 0;
	u8 vf_chg = 0;
	u32 **tbl_iout = NULL, **tbl_vf = NULL, **tbl_cvol = NULL, **tbl_csoc = NULL;

	want = atomic_read(&yucca_fc_enabled) &&
	       (atomic_read(&yucca_fc_mode) == YUCCA_FC_MODE_FULL) &&
	       atomic_read(&yucca_fc_dc_step) &&
	       !atomic_read(&yucca_fc_tripped);

	mutex_lock(&yucca_fc_dc_ram_lock);
	if (want == yucca_fc_dc_ram_applied) {
		mutex_unlock(&yucca_fc_dc_ram_lock);
		if (force_psy_wake) {
			psy = power_supply_get_by_name("battery");
			if (psy) {
				power_supply_changed(psy);
				power_supply_put(psy);
			}
		}
		return;
	}

	psy = power_supply_get_by_name("battery");
	if (!psy)
		goto out_unlock;
	battery = power_supply_get_drvdata(psy);
	if (!battery || IS_ERR(battery))
		goto out_unlock;
	if (copy_from_kernel_nofault(&pdata, (char *)battery + 8, sizeof(pdata)) != 0 ||
	    !pdata || IS_ERR(pdata))
		goto out_unlock;

	if (want) {
		u32 row0[YUCCA_FC_DC_MAX_STEPS] = {0};
		u32 mask = 0;

		if (!yucca_fc_resolve_dc_offsets_locked())
			goto out_unlock;
		if (copy_from_kernel_nofault(&dc_step,
					     (char *)battery + yucca_fc_dc_off.dc_step_num,
					     sizeof(dc_step)) != 0 ||
		    copy_from_kernel_nofault(&age_len,
					     (char *)pdata + yucca_fc_dc_off.pdata_age_len,
					     sizeof(age_len)) != 0 ||
		    copy_from_kernel_nofault(&cur_idx,
					     (char *)battery + yucca_fc_dc_off.dc_step_idx,
					     sizeof(cur_idx)) != 0 ||
		    copy_from_kernel_nofault(&vf_chg,
					     (char *)battery + yucca_fc_dc_off.dc_vf_chg,
					     sizeof(vf_chg)) != 0)
			goto out_unlock;

		if (dc_step < 2 || dc_step > YUCCA_FC_DC_MAX_STEPS ||
		    (yucca_fc_dt_dc_steps > 0 && dc_step != yucca_fc_dt_dc_steps) ||
		    age_len < 1 || age_len > YUCCA_FC_DC_MAX_AGE ||
		    (yucca_fc_dt_age_len > 1 && age_len != yucca_fc_dt_age_len) ||
		    cur_idx < -1 || cur_idx >= (s32)dc_step || vf_chg > 1) {
			pr_warn("yucca_fast_charge: DC RAM validation failed (steps=%u dt=%u age=%u dt_age=%u idx=%d vf_chg=%u)\n",
				dc_step, yucca_fc_dt_dc_steps, age_len,
				yucca_fc_dt_age_len, cur_idx, vf_chg);
			goto out_unlock;
		}

		if (!yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_iout,
					       age_len, &tbl_iout))
			goto out_unlock;
		if (copy_from_kernel_nofault(row0, tbl_iout[0], dc_step * sizeof(u32)) != 0)
			goto out_unlock;
		if (yucca_fc_dt_iout_row0_valid && yucca_fc_dt_dc_steps == dc_step) {
			if (memcmp(row0, yucca_fc_dt_iout_row0, dc_step * sizeof(u32)) != 0) {
				pr_warn("yucca_fast_charge: DC RAM iout row0 mismatch vs DT, aborting\n");
				goto out_unlock;
			}
		} else if (row0[0] < YUCCA_FC_DC_MIN_CC_MA || row0[0] > 16000) {
			goto out_unlock;
		}

		for (r = 0; r < age_len; r++) {
			u32 peak = tbl_iout[r][0];

			for (c = 0; c < dc_step; c++) {
				yucca_fc_orig_dc_iout[r][c] = tbl_iout[r][c];
				tbl_iout[r][c] = peak;
			}
		}

		if (yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_vf,
					      age_len, &tbl_vf)) {
			u32 vf_last = 0;

			if (copy_from_kernel_nofault(&vf_last, &tbl_vf[0][dc_step - 1],
						     sizeof(vf_last)) == 0 &&
			    vf_last >= 4100 && vf_last <= 4600) {
				for (r = 0; r < age_len; r++) {
					u32 target = tbl_vf[r][dc_step - 1];

					for (c = 0; c < dc_step; c++) {
						yucca_fc_orig_dc_vf[r][c] = tbl_vf[r][c];
						tbl_vf[r][c] = target;
					}
				}
				mask |= (1U << 0);
			}
		}

		if (yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_cvol,
					      age_len, &tbl_cvol)) {
			u32 cv_last = 0;

			if (copy_from_kernel_nofault(&cv_last, &tbl_cvol[0][dc_step - 1],
						     sizeof(cv_last)) == 0 &&
			    cv_last >= 4000 && cv_last <= 4600) {
				for (r = 0; r < age_len; r++) {
					u32 target = tbl_cvol[r][dc_step - 1];

					for (c = 0; c < dc_step; c++) {
						yucca_fc_orig_dc_cvol[r][c] = tbl_cvol[r][c];
						tbl_cvol[r][c] = target;
					}
				}
				mask |= (1U << 1);
			}
		}

		if (yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_csoc,
					      age_len, &tbl_csoc)) {
			u32 cs0 = 0;

			if (copy_from_kernel_nofault(&cs0, &tbl_csoc[0][0],
						     sizeof(cs0)) == 0 &&
			    cs0 >= 1 && cs0 <= 100) {
				for (r = 0; r < age_len; r++) {
					for (c = 0; c < dc_step; c++) {
						u32 soc = (c == dc_step - 1)
							? 90U
							: min(80U + c * 2U, 88U);

						yucca_fc_orig_dc_csoc[r][c] = tbl_csoc[r][c];
						tbl_csoc[r][c] = soc;
					}
				}
				mask |= (1U << 2);
			}
		}

		yucca_fc_dc_saved_age = age_len;
		yucca_fc_dc_saved_steps = dc_step;
		yucca_fc_dc_saved_mask = mask;
		yucca_fc_dc_ram_applied = true;
		atomic_set(&yucca_fc_dc_ram_patched, 1);
		yucca_fc_trigger_wired_reeval(battery, &yucca_fc_dc_off);
		did_change = true;
		pr_info("yucca_fast_charge: DC RAM locked (age=%u steps=%u peak=%u mask=0x%x)\n",
			age_len, dc_step, row0[0], mask);
	} else {
		if (!yucca_fc_dc_off_valid)
			goto out_unlock;
		if (copy_from_kernel_nofault(&dc_step,
					     (char *)battery + yucca_fc_dc_off.dc_step_num,
					     sizeof(dc_step)) != 0 ||
		    copy_from_kernel_nofault(&age_len,
					     (char *)pdata + yucca_fc_dc_off.pdata_age_len,
					     sizeof(age_len)) != 0)
			goto out_unlock;
		if (dc_step != yucca_fc_dc_saved_steps || age_len != yucca_fc_dc_saved_age)
			goto out_unlock;

		if (yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_iout,
					      age_len, &tbl_iout)) {
			for (r = 0; r < age_len; r++)
				for (c = 0; c < dc_step; c++)
					tbl_iout[r][c] = yucca_fc_orig_dc_iout[r][c];
		}
		if ((yucca_fc_dc_saved_mask & (1U << 0)) &&
		    yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_vf,
					      age_len, &tbl_vf)) {
			for (r = 0; r < age_len; r++)
				for (c = 0; c < dc_step; c++)
					tbl_vf[r][c] = yucca_fc_orig_dc_vf[r][c];
		}
		if ((yucca_fc_dc_saved_mask & (1U << 1)) &&
		    yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_cvol,
					      age_len, &tbl_cvol)) {
			for (r = 0; r < age_len; r++)
				for (c = 0; c < dc_step; c++)
					tbl_cvol[r][c] = yucca_fc_orig_dc_cvol[r][c];
		}
		if ((yucca_fc_dc_saved_mask & (1U << 2)) &&
		    yucca_fc_validate_2d_rows(pdata, yucca_fc_dc_off.pdata_dc_csoc,
					      age_len, &tbl_csoc)) {
			for (r = 0; r < age_len; r++)
				for (c = 0; c < dc_step; c++)
					tbl_csoc[r][c] = yucca_fc_orig_dc_csoc[r][c];
		}

		yucca_fc_dc_ram_applied = false;
		atomic_set(&yucca_fc_dc_ram_patched, 0);
		yucca_fc_trigger_wired_reeval(battery, &yucca_fc_dc_off);
		did_change = true;
		pr_info("yucca_fast_charge: DC RAM restored (age=%u steps=%u mask=0x%x)\n",
			age_len, dc_step, yucca_fc_dc_saved_mask);
	}

out_unlock:
	mutex_unlock(&yucca_fc_dc_ram_lock);
	if (psy) {
		if (did_change || force_psy_wake)
			power_supply_changed(psy);
		power_supply_put(psy);
	}
}

/* Optional guarded S25 (6.6+) STWLC89 Qi2 MPP live unlock. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
static DEFINE_MUTEX(yucca_fc_qi2_lock);
static bool yucca_fc_qi2_applied;
static u8 yucca_fc_qi2_orig_dis;
static u32 yucca_fc_qi2_orig_max_cnt;
static u32 yucca_fc_qi2_orig_epp[4];

static void yucca_fc_qi2_mpp_set(bool enable)
{
	struct power_supply *psy;
	void *drvdata, *pdata = NULL;
	struct device_node *np;
	u8 mpp_dis = 0;
	u32 max_cnt = 0, epp[4] = {0};

	if (!IS_ENABLED(CONFIG_OF))
		return;
	np = of_find_node_with_property(NULL, "battery,mpp_disable");
	if (!np)
		return;
	of_node_put(np);

	mutex_lock(&yucca_fc_qi2_lock);
	if (enable == yucca_fc_qi2_applied) {
		mutex_unlock(&yucca_fc_qi2_lock);
		return;
	}

	psy = power_supply_get_by_name("mfc-charger");
	if (!psy) {
		mutex_unlock(&yucca_fc_qi2_lock);
		return;
	}
	drvdata = power_supply_get_drvdata(psy);
	if (!drvdata || IS_ERR(drvdata))
		goto out_put;
	if (copy_from_kernel_nofault(&pdata, (char *)drvdata + 0x10, sizeof(pdata)) != 0 ||
	    !pdata || IS_ERR(pdata))
		goto out_put;
	if (copy_from_kernel_nofault(&mpp_dis, (char *)pdata + 0x17c, sizeof(mpp_dis)) != 0 ||
	    mpp_dis > 1)
		goto out_put;

	if (enable) {
		if (copy_from_kernel_nofault(&max_cnt, (char *)pdata + 0x14c, sizeof(max_cnt)) != 0 ||
		    copy_from_kernel_nofault(&epp[0], (char *)pdata + 0x168, sizeof(epp[0])) != 0 ||
		    copy_from_kernel_nofault(&epp[1], (char *)pdata + 0x16c, sizeof(epp[1])) != 0 ||
		    copy_from_kernel_nofault(&epp[2], (char *)pdata + 0x170, sizeof(epp[2])) != 0 ||
		    copy_from_kernel_nofault(&epp[3], (char *)pdata + 0x174, sizeof(epp[3])) != 0)
			goto out_put;
		yucca_fc_qi2_orig_dis = mpp_dis;
		*(u8 *)((char *)pdata + 0x17c) = 0;
		if (max_cnt >= 1 && max_cnt <= 30 &&
		    epp[0] <= 10000 && epp[1] <= 10000 && epp[2] <= 10000 && epp[3] <= 10000) {
			yucca_fc_qi2_orig_max_cnt = max_cnt;
			memcpy(yucca_fc_qi2_orig_epp, epp, sizeof(epp));
			*(u32 *)((char *)pdata + 0x14c) = 15;
			*(u32 *)((char *)pdata + 0x168) = 0;
			*(u32 *)((char *)pdata + 0x16c) = 0;
			*(u32 *)((char *)pdata + 0x170) = 0;
			*(u32 *)((char *)pdata + 0x174) = 500;
		} else {
			yucca_fc_qi2_orig_max_cnt = 0;
		}
		yucca_fc_qi2_applied = true;
		pr_info("yucca_fast_charge: qi2_mpp enabled (mpp_disable %u->0)\n", mpp_dis);
	} else {
		*(u8 *)((char *)pdata + 0x17c) = yucca_fc_qi2_orig_dis;
		if (yucca_fc_qi2_orig_max_cnt) {
			*(u32 *)((char *)pdata + 0x14c) = yucca_fc_qi2_orig_max_cnt;
			*(u32 *)((char *)pdata + 0x168) = yucca_fc_qi2_orig_epp[0];
			*(u32 *)((char *)pdata + 0x16c) = yucca_fc_qi2_orig_epp[1];
			*(u32 *)((char *)pdata + 0x170) = yucca_fc_qi2_orig_epp[2];
			*(u32 *)((char *)pdata + 0x174) = yucca_fc_qi2_orig_epp[3];
		}
		yucca_fc_qi2_applied = false;
		pr_info("yucca_fast_charge: qi2_mpp restored\n");
	}

out_put:
	power_supply_put(psy);
	mutex_unlock(&yucca_fc_qi2_lock);
}
#else
static inline void yucca_fc_qi2_mpp_set(bool enable) { (void)enable; }
#endif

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
static bool yucca_fc_vote_probed;

struct yucca_fc_thm_ctx {
	int channel;
	int source;
	bool valid;
};

static int yucca_fc_thm_entry_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct yucca_fc_thm_ctx *tctx = (struct yucca_fc_thm_ctx *)ri->data;

	tctx->valid = false;
	tctx->channel = -1;
	tctx->source = -1;
#ifdef CONFIG_ARM64
	if (atomic_read(&yucca_fc_enabled)) {
		const char *info = (const char *)regs->regs[1];

		if (info && !IS_ERR(info) &&
		    copy_from_kernel_nofault(&tctx->source,
					     info + YUCCA_FC_THM_OFF_SOURCE,
					     sizeof(tctx->source)) == 0 &&
		    copy_from_kernel_nofault(&tctx->channel,
					     info + YUCCA_FC_THM_OFF_CHANNEL,
					     sizeof(tctx->channel)) == 0) {
			tctx->valid = true;
		}
	}
#endif
	return 0;
}

static int yucca_fc_ret_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct yucca_fc_thm_ctx *tctx = (struct yucca_fc_thm_ctx *)ri->data;
	int temp, adj, mode, hard_limit, prev_trip, ch;
	bool tripped, is_charging;

	if (!atomic_read(&yucca_fc_enabled))
		return 0;

	temp = (int)regs_return_value(regs);
	if (temp <= -200 || temp >= 900)
		return 0;

	mode = atomic_read(&yucca_fc_mode);
	hard_limit = atomic_read(&yucca_fc_hard_limit);
	prev_trip = atomic_read(&yucca_fc_tripped);
	adj = temp;

	is_charging = atomic_read(&yucca_fc_charging) != 0;

	if (!tctx->valid) {
		/* Conservative fallback if thm_info could not be read: never trip at 58 C IC temp */
		if (is_charging && temp < 520)
			adj = yucca_fc_map_bat_v3(temp, YUCCA_FC_MODE_BALANCED,
						hard_limit, prev_trip != 0);
		goto apply_adj;
	}

	/*
	 * Some Samsung builds mark dchg_thm_info with CHG_ADC (source=3) rather than
	 * AP ADC channel 0; on One UI 9 pca9481 die_temp is read via power_supply instead
	 * of sec_bat_get_temperature(), so real_dchg may stay 0 while real_chg tracks IC.
	 * Never reclassify the USB thermistor channel.
	 */
	ch = (tctx->source == YUCCA_FC_THM_SRC_CHG_ADC &&
	      tctx->channel != YUCCA_FC_CH_USB)
		? YUCCA_FC_CH_DCHG
		: tctx->channel;

	switch (ch) {
	case YUCCA_FC_CH_BAT:
	case YUCCA_FC_CH_SUB_BAT:
		tripped = yucca_fc_trip_update(YUCCA_FC_TRIP_BAT, temp,
					       hard_limit, YUCCA_FC_HYST);
		adj = is_charging
			? yucca_fc_map_bat_v3(temp, mode, hard_limit, tripped)
			: temp;
		if (ch == YUCCA_FC_CH_BAT) {
			atomic_set(&yucca_fc_last_real_temp, temp);
			atomic_set(&yucca_fc_last_adj_temp, adj);
		}
		if ((tripped ? 1 : 0) != prev_trip) {
			pr_info("yucca_fast_charge: bat trip=%d mask=0x%x (real_bat=%d limit=%d)\n",
				tripped ? 1 : 0, atomic_read(&yucca_fc_trip_mask),
				temp, hard_limit);
			schedule_work(&yucca_fc_sync_work);
		}
		break;

	case YUCCA_FC_CH_WPC:
		atomic_set(&yucca_fc_last_real_wpc, temp);
		tripped = yucca_fc_trip_update(YUCCA_FC_TRIP_WPC, temp,
					       yucca_fc_wpc_limit(hard_limit),
					       YUCCA_FC_WPC_HYST);
		adj = is_charging
			? yucca_fc_map_bat_v3(temp, mode, hard_limit, tripped)
			: temp;
		if ((tripped ? 1 : 0) != prev_trip) {
			pr_info("yucca_fast_charge: wpc trip=%d mask=0x%x (real_wpc=%d)\n",
				tripped ? 1 : 0, atomic_read(&yucca_fc_trip_mask), temp);
			schedule_work(&yucca_fc_sync_work);
		}
		break;

	case YUCCA_FC_CH_CHG:
	case YUCCA_FC_CH_DCHG:
		if (ch == YUCCA_FC_CH_CHG)
			atomic_set(&yucca_fc_last_real_chg, temp);
		else
			atomic_set(&yucca_fc_last_real_dchg, temp);
		tripped = yucca_fc_trip_update(YUCCA_FC_TRIP_IC, temp,
					       yucca_fc_ic_hard_limit(mode),
					       YUCCA_FC_IC_HYST);
		adj = is_charging
			? yucca_fc_map_ic_v3(temp, mode, tripped)
			: temp;
		if ((tripped ? 1 : 0) != prev_trip) {
			pr_info("yucca_fast_charge: ic trip=%d mask=0x%x (ch=%d src=%d real_ic=%d limit=%d)\n",
				tripped ? 1 : 0, atomic_read(&yucca_fc_trip_mask),
				ch, tctx->source, temp, yucca_fc_ic_hard_limit(mode));
			schedule_work(&yucca_fc_sync_work);
		}
		break;

	case YUCCA_FC_CH_USB:
		atomic_set(&yucca_fc_last_real_usb, temp);
		tripped = yucca_fc_trip_update(YUCCA_FC_TRIP_USB, temp,
					       YUCCA_FC_USB_HARD_LIMIT,
					       YUCCA_FC_USB_HYST);
		if ((tripped ? 1 : 0) != prev_trip) {
			pr_info("yucca_fast_charge: usb trip=%d mask=0x%x (real_usb=%d)\n",
				tripped ? 1 : 0, atomic_read(&yucca_fc_trip_mask), temp);
			schedule_work(&yucca_fc_sync_work);
		}
		return 0; /* NEVER spoof USB port temperature */

	case YUCCA_FC_CH_BLKT:
	default:
		return 0;
	}

apply_adj:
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
	if (!attr || !attr->attr.name)
		return 0;

	buf = (char *)regs->regs[2];
	count = (size_t)regs->regs[3];

	if (strcmp(attr->attr.name, "lrp") == 0) {
		int real_lrp = 0, adj_lrp = 0;
		int hard_limit = atomic_read(&yucca_fc_hard_limit);
		int mode = atomic_read(&yucca_fc_mode);
		int cur_trip = atomic_read(&yucca_fc_tripped);
		bool next_trip = cur_trip != 0;

		if (yucca_fc_parse_sysfs_int(buf, count, &real_lrp)) {
			next_trip = yucca_fc_trip_update(YUCCA_FC_TRIP_LRP, real_lrp,
							 hard_limit, YUCCA_FC_HYST);
			if ((next_trip ? 1 : 0) != cur_trip) {
				pr_info("yucca_fast_charge: lrp trip=%d mask=0x%x (real_lrp=%d limit=%d)\n",
					next_trip ? 1 : 0, atomic_read(&yucca_fc_trip_mask),
					real_lrp, hard_limit);
				schedule_work(&yucca_fc_sync_work);
			}
		}
		if (atomic_read(&yucca_fc_charging)) {
			yucca_fc_rewrite_lrp_buf_v2(buf, count, mode, hard_limit,
						    next_trip, &real_lrp, &adj_lrp);
		} else {
			adj_lrp = real_lrp;
		}
		if (real_lrp > -200 && real_lrp < 900) {
			atomic_set(&yucca_fc_last_real_lrp, real_lrp);
			atomic_set(&yucca_fc_last_adj_lrp, adj_lrp);
		}
	} else if (strcmp(attr->attr.name, "siop_level") == 0) {
		if (atomic_read(&yucca_fc_siop_lock) &&
		    !atomic_read(&yucca_fc_tripped) &&
		    yucca_fc_rewrite_siop_buf(buf, count)) {
			atomic_inc(&yucca_fc_siop_blocked);
		}
	}
#endif
	return 0;
}

static bool yucca_fc_read_vote_names(const void *vote_ptr, int event,
				     char *vname, size_t vlen,
				     char *ename, size_t elen)
{
	const char *name_p = NULL;
	const char *const *vnames_p = NULL;
	const char *ev_p = NULL;
	int num = 0;

	vname[0] = '\0';
	ename[0] = '\0';
	if (!vote_ptr || IS_ERR(vote_ptr))
		return false;

	if (copy_from_kernel_nofault(&name_p, (const char *)vote_ptr + YUCCA_FC_VOTE_OFF_NAME,
				     sizeof(name_p)) != 0 || !name_p || IS_ERR(name_p))
		return false;
	if (strncpy_from_kernel_nofault(vname, name_p, vlen) <= 0)
		return false;
	vname[vlen - 1] = '\0';

	if (event >= 0 &&
	    copy_from_kernel_nofault(&num, (const char *)vote_ptr + YUCCA_FC_VOTE_OFF_NUM,
				     sizeof(num)) == 0 &&
	    event < num &&
	    copy_from_kernel_nofault(&vnames_p, (const char *)vote_ptr + YUCCA_FC_VOTE_OFF_VNAMES,
				     sizeof(vnames_p)) == 0 &&
	    vnames_p && !IS_ERR(vnames_p) &&
	    copy_from_kernel_nofault(&ev_p, vnames_p + event, sizeof(ev_p)) == 0 &&
	    ev_p && !IS_ERR(ev_p)) {
		if (strncpy_from_kernel_nofault(ename, ev_p, elen) > 0)
			ename[elen - 1] = '\0';
	}
	return true;
}

static int yucca_fc_vote_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
#ifdef CONFIG_ARM64
	const void *vote_ptr;
	int event, en, val, mode;
	bool tripped, is_cur_rail;
	const char *fname;
	char vname[16];
	char ename[32];

	if (!atomic_read(&yucca_fc_enabled))
		return 0;

	vote_ptr = (const void *)regs->regs[0];
	event = (int)regs->regs[1];
	en = (int)regs->regs[2];
	val = (int)regs->regs[3];
	fname = (const char *)regs->regs[4];
	mode = atomic_read(&yucca_fc_mode);
	tripped = atomic_read(&yucca_fc_tripped) != 0;

	if (!yucca_fc_read_vote_names(vote_ptr, event, vname, sizeof(vname),
				      ename, sizeof(ename)))
		return 0;

	/* 0) Track wired/wireless charging attach & detach cleanly */
	if (strcmp(vname, "CHGEN") == 0 && strcmp(ename, "VOTER_CABLE") == 0) {
		if (en == 0) {
			atomic_set(&yucca_fc_charging, 0);
			atomic_set(&yucca_fc_dc_active, 0);
			atomic_set(&yucca_fc_ibat_valid, 0);
			yucca_fc_ic_gov_reset();
		} else if (val == 0) {
			atomic_set(&yucca_fc_charging, 1);
		}
		return 0;
	}

	/* 1) Wired PPS DC float-voltage unlock (DCFV + VOTER_DC_STEP_CHARGE) */
	if (strcmp(vname, "DCFV") == 0 && strcmp(ename, "VOTER_DC_STEP_CHARGE") == 0) {
		if (en == 0) {
			atomic_set(&yucca_fc_dc_active, 0);
			yucca_fc_ic_gov_reset();
			return 0;
		}
		atomic_set(&yucca_fc_charging, 1);
		atomic_set(&yucca_fc_dc_active, 1);
		if (atomic_read(&yucca_fc_dc_step) && !tripped) {
			int lifted_fv = yucca_fc_lift_dc_fv_mv_v3(
				val, mode, tripped, atomic_read(&yucca_fc_dt_dc_fv_mv));
			if (lifted_fv > val) {
				regs->regs[3] = (u64)(s64)lifted_fv;
				atomic_inc(&yucca_fc_dc_fv_lifted);
			}
		}
		return 0;
	}

	/* 2) Wired PPS DC step-current unlock across ALL VOTER_CABLE callers */
	if (strcmp(vname, "FCC") == 0 &&
	    (strcmp(ename, "VOTER_CABLE") == 0 || event == YUCCA_FC_VOTER_CSTEP_FCC)) {
		bool is_dc_caller;

		if (en == 0) {
			atomic_set(&yucca_fc_charging, 0);
			atomic_set(&yucca_fc_dc_active, 0);
			atomic_set(&yucca_fc_ibat_valid, 0);
			yucca_fc_ic_gov_reset();
			return 0;
		}
		if (val > 0)
			atomic_set(&yucca_fc_charging, 1);
		is_dc_caller = (fname && strstr(fname, "dc_step_charging") != NULL);
		if (is_dc_caller)
			atomic_set(&yucca_fc_dc_active, 1);
		else if (val <= 2000)
			atomic_set(&yucca_fc_dc_active, 0);

		if (atomic_read(&yucca_fc_dc_step) &&
		    (is_dc_caller || atomic_read(&yucca_fc_dc_active))) {
			int peak = atomic_read(&yucca_fc_dc_peak_ma);
			int lifted = yucca_fc_lift_dc_step_ma_v3(
				val, mode, tripped,
				atomic_read(&yucca_fc_dt_dc_peak_ma), &peak);

			if (peak != atomic_read(&yucca_fc_dc_peak_ma))
				atomic_set(&yucca_fc_dc_peak_ma, peak);
			if (mode == YUCCA_FC_MODE_FULL) {
				/* Full Power parity with fk-samsung: no 57 C 82% pre-throttle */
				if (atomic_read(&yucca_fc_ic_gov_tier) != 0 ||
				    atomic_read(&yucca_fc_ic_gov_cap_ma) != 0)
					yucca_fc_ic_gov_reset();
			} else if (!tripped) {
				int real_chg = atomic_read(&yucca_fc_last_real_chg);
				int real_dchg = atomic_read(&yucca_fc_last_real_dchg);
				int real_ic = (real_dchg > real_chg) ? real_dchg : real_chg;
				int gov_tier = yucca_fc_ic_gov_update(real_ic);
				int pre = lifted;

				lifted = yucca_fc_apply_ic_governor_tier_ma(lifted, gov_tier);
				atomic_set(&yucca_fc_ic_gov_cap_ma,
					   (gov_tier && lifted < pre) ? lifted : 0);
			}
			if (lifted != val) {
				regs->regs[3] = (u64)(s64)lifted;
				if (lifted > val)
					atomic_inc(&yucca_fc_dc_lifted);
			}
		}
		return 0;
	}

	if (en == 0 || tripped)
		return 0;

	is_cur_rail = (strcmp(vname, "FCC") == 0 ||
		       strcmp(vname, "ICL") == 0 ||
		       strcmp(vname, "IV") == 0);

	/* 3) VOTER_SIOP total bypass (FCC / ICL / IV) */
	if (atomic_read(&yucca_fc_siop_lock) && is_cur_rail && val > 0 &&
	    strcmp(ename, "VOTER_SIOP") == 0) {
		regs->regs[2] = 0;
		atomic_inc(&yucca_fc_siop_blocked);
		return 0;
	}

	/* 4) Switching-charger step unlock in Full mode (FCC / FV) */
	if (atomic_read(&yucca_fc_dc_step) && mode == YUCCA_FC_MODE_FULL &&
	    (strcmp(vname, "FCC") == 0 || strcmp(vname, "FV") == 0) &&
	    strcmp(ename, "VOTER_STEP_CHARGE") == 0) {
		regs->regs[2] = 0;
		atomic_inc(&yucca_fc_dc_lifted);
		return 0;
	}

	/* 5) Full-mode thermal voter safety net (only while !tripped) */
	if (mode == YUCCA_FC_MODE_FULL && is_cur_rail && val > 0 &&
	    (strcmp(ename, "VOTER_LRP_TEMP") == 0 ||
	     strcmp(ename, "VOTER_MIX_LIMIT") == 0 ||
	     strcmp(ename, "VOTER_CHG_TEMP") == 0)) {
		regs->regs[2] = 0;
		return 0;
	}

	/* 6) Wireless WPC step/temp voter unlock (FCC / ICL / IV) */
	if (atomic_read(&yucca_fc_wpc_step) && is_cur_rail && val > 0 &&
	    (strcmp(ename, "VOTER_WPC_CUR") == 0 ||
	     (fname && (strstr(fname, "wpc_temp") || strstr(fname, "wpc_step"))))) {
		regs->regs[2] = 0;
		atomic_inc(&yucca_fc_wpc_lifted);
		return 0;
	}
#endif
	return 0;
}

static struct kretprobe yucca_fc_krp;
static struct kprobe yucca_fc_lrp_kp;
static struct kprobe yucca_fc_vote_kp;

/* Must be called with yucca_fc_lock held. */
static int yucca_fc_attach_locked(void)
{
	int ret = 0;

	if (!yucca_fc_probed) {
		/* Reset kretprobe struct cleanly before every (re-)registration. */
		memset(&yucca_fc_krp, 0, sizeof(yucca_fc_krp));
		yucca_fc_krp.kp.symbol_name = YUCCA_FC_TARGET_SYM;
		yucca_fc_krp.entry_handler = yucca_fc_thm_entry_handler;
		yucca_fc_krp.handler = yucca_fc_ret_handler;
		yucca_fc_krp.data_size = sizeof(struct yucca_fc_thm_ctx);
		yucca_fc_krp.maxactive = 32;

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

	if (!yucca_fc_vote_probed) {
		int vote_ret;

		memset(&yucca_fc_vote_kp, 0, sizeof(yucca_fc_vote_kp));
		yucca_fc_vote_kp.symbol_name = YUCCA_FC_VOTE_SYM;
		yucca_fc_vote_kp.pre_handler = yucca_fc_vote_pre_handler;

		vote_ret = register_kprobe(&yucca_fc_vote_kp);
		if (vote_ret == 0) {
			yucca_fc_vote_probed = true;
			pr_info("yucca_fast_charge: attached DC-step vote kprobe to %s\n",
				YUCCA_FC_VOTE_SYM);
		} else if (vote_ret != -ENOENT) {
			pr_warn("yucca_fast_charge: vote kprobe %s failed (%d)\n",
				YUCCA_FC_VOTE_SYM, vote_ret);
		}
	}
	return ret;
}

/* Must be called with yucca_fc_lock held. */
static void yucca_fc_detach_locked(void)
{
	if (yucca_fc_vote_probed) {
		unregister_kprobe(&yucca_fc_vote_kp);
		yucca_fc_vote_probed = false;
		pr_info("yucca_fast_charge: detached DC-step vote kprobe from %s\n",
			YUCCA_FC_VOTE_SYM);
	}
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
	if (atomic_read(&yucca_fc_enabled))
		yucca_fc_dc_ram_sync(true);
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
		cancel_work_sync(&yucca_fc_sync_work);
		mutex_lock(&yucca_fc_dc_ram_lock);
		yucca_fc_dc_off_valid = false;
		yucca_fc_dc_ram_applied = false;
		atomic_set(&yucca_fc_dc_ram_patched, 0);
		mutex_unlock(&yucca_fc_dc_ram_lock);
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

static int yucca_fc_stat_show(struct seq_file *m, void *v)
{
	seq_printf(m,
		   "version=%d\n"
		   "enabled=%d\n"
		   "mode=%d\n"
		   "hard_limit=%d\n"
		   "siop_lock=%d\n"
		   "dc_step=%d\n"
		   "wpc_step=%d\n"
		   "tripped=%d\n"
		   "real_temp=%d\n"
		   "adj_temp=%d\n"
		   "real_lrp=%d\n"
		   "adj_lrp=%d\n"
		   "siop_blocked=%d\n"
		   "dc_peak_ma=%d\n"
		   "dc_step_lifted=%d\n"
		   "wpc_step_lifted=%d\n"
		   "trip_mask=%u\n"
		   "real_chg=%d\n"
		   "real_dchg=%d\n"
		   "real_usb=%d\n"
		   "real_wpc=%d\n"
		   "dc_active=%d\n"
		   "dc_fv_mv=%d\n"
		   "dc_fv_lifted=%d\n"
		   "charging=%d\n"
		   "dc_ram_patched=%d\n"
		   "ic_gov_tier=%d\n"
		   "ic_gov_cap_ma=%d\n"
		   "ic_gov_rel_blocked=%d\n"
		   "ibat_ma=%d\n"
		   "vbat_mv=%d\n",
		   YUCCA_FC_VERSION,
		   atomic_read(&yucca_fc_enabled),
		   atomic_read(&yucca_fc_mode),
		   atomic_read(&yucca_fc_hard_limit),
		   atomic_read(&yucca_fc_siop_lock),
		   atomic_read(&yucca_fc_dc_step),
		   atomic_read(&yucca_fc_wpc_step),
		   atomic_read(&yucca_fc_tripped),
		   atomic_read(&yucca_fc_last_real_temp),
		   atomic_read(&yucca_fc_last_adj_temp),
		   atomic_read(&yucca_fc_last_real_lrp),
		   atomic_read(&yucca_fc_last_adj_lrp),
		   atomic_read(&yucca_fc_siop_blocked),
		   atomic_read(&yucca_fc_dc_peak_ma),
		   atomic_read(&yucca_fc_dc_lifted),
		   atomic_read(&yucca_fc_wpc_lifted),
		   (unsigned int)atomic_read(&yucca_fc_trip_mask),
		   atomic_read(&yucca_fc_last_real_chg),
		   atomic_read(&yucca_fc_last_real_dchg),
		   atomic_read(&yucca_fc_last_real_usb),
		   atomic_read(&yucca_fc_last_real_wpc),
		   atomic_read(&yucca_fc_dc_active),
		   atomic_read(&yucca_fc_dt_dc_fv_mv),
		   atomic_read(&yucca_fc_dc_fv_lifted),
		   atomic_read(&yucca_fc_charging),
		   atomic_read(&yucca_fc_dc_ram_patched),
		   atomic_read(&yucca_fc_ic_gov_tier),
		   atomic_read(&yucca_fc_ic_gov_cap_ma),
		   atomic_read(&yucca_fc_ic_gov_rel_blocked),
		   atomic_read(&yucca_fc_ibat_ma),
		   atomic_read(&yucca_fc_vbat_mv));
	return 0;
}

static int yucca_fc_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, yucca_fc_stat_show, NULL);
}

static void yucca_fc_apply_cfg(const struct yucca_fc_cfg *cfg)
{
	atomic_set(&yucca_fc_mode, cfg->mode);
	atomic_set(&yucca_fc_hard_limit, cfg->hard_limit);
	atomic_set(&yucca_fc_siop_lock, cfg->siop_lock);
	atomic_set(&yucca_fc_dc_step, cfg->dc_step);
	atomic_set(&yucca_fc_wpc_step, cfg->wpc_step);
	/* Re-evaluate BAT/LRP/WPC/IC trip bits against new config immediately */
	{
		int bat = atomic_read(&yucca_fc_last_real_temp);
		int lrp = atomic_read(&yucca_fc_last_real_lrp);
		int wpc = atomic_read(&yucca_fc_last_real_wpc);
		int chg = atomic_read(&yucca_fc_last_real_chg);
		int dchg = atomic_read(&yucca_fc_last_real_dchg);
		int ic = (dchg > chg) ? dchg : chg;

		if (bat > 0)
			yucca_fc_trip_update(YUCCA_FC_TRIP_BAT, bat,
					     cfg->hard_limit, YUCCA_FC_HYST);
		if (lrp > 0)
			yucca_fc_trip_update(YUCCA_FC_TRIP_LRP, lrp,
					     cfg->hard_limit, YUCCA_FC_HYST);
		if (wpc > 0)
			yucca_fc_trip_update(YUCCA_FC_TRIP_WPC, wpc,
					     yucca_fc_wpc_limit(cfg->hard_limit),
					     YUCCA_FC_WPC_HYST);
		if (ic > 0)
			yucca_fc_trip_update(YUCCA_FC_TRIP_IC, ic,
					     yucca_fc_ic_hard_limit(cfg->mode),
					     YUCCA_FC_IC_HYST);
		if (cfg->mode == YUCCA_FC_MODE_FULL)
			yucca_fc_ic_gov_reset();
	}
}

static ssize_t yucca_fc_proc_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct yucca_fc_verify_ctx *ctx;
	struct yucca_fc_cfg cfg;
	size_t len, trimmed_len, tok_len;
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
		atomic_set(&yucca_fc_tripped, 0);
		atomic_set(&yucca_fc_trip_mask, 0);
		atomic_set(&yucca_fc_charging, 0);
		atomic_set(&yucca_fc_dc_active, 0);
		atomic_set(&yucca_fc_ibat_valid, 0);
		yucca_fc_ic_gov_reset();
		cancel_work_sync(&yucca_fc_psy_work);
		cancel_work_sync(&yucca_fc_sync_work);
		yucca_fc_dc_ram_sync(true);
		yucca_fc_qi2_mpp_set(false);
#ifdef CONFIG_KRETPROBES
		cancel_work_sync(&yucca_fc_attach_work);
		mutex_lock(&yucca_fc_lock);
		yucca_fc_detach_locked();
		mutex_unlock(&yucca_fc_lock);
#endif
		pr_info("yucca_fast_charge: enabled=0 (unloaded)\n");
		goto out;
	}

	/* Live config update ("cfg mode=... hard_limit=... siop_lock=...") when already active. */
	if (trimmed_len >= 4 && memcmp(ctx->kbuf, "cfg", 3) == 0 &&
	    yucca_is_ascii_space(ctx->kbuf[3])) {
		if (!atomic_read(&yucca_fc_enabled)) {
			ret = -EACCES;
			goto out;
		}
		cfg.mode = atomic_read(&yucca_fc_mode);
		cfg.hard_limit = atomic_read(&yucca_fc_hard_limit);
		cfg.siop_lock = atomic_read(&yucca_fc_siop_lock);
		cfg.dc_step = atomic_read(&yucca_fc_dc_step);
		cfg.wpc_step = atomic_read(&yucca_fc_wpc_step);
		yucca_fc_parse_cfg_tokens(ctx->kbuf + 4, trimmed_len - 4, &cfg);
		yucca_fc_apply_cfg(&cfg);
		yucca_fc_dc_ram_sync(true);
		yucca_fc_qi2_mpp_set(cfg.wpc_step != 0);
		pr_info("yucca_fast_charge: updated cfg mode=%d hard_limit=%d siop_lock=%d dc_step=%d wpc_step=%d\n",
			cfg.mode, cfg.hard_limit, cfg.siop_lock, cfg.dc_step, cfg.wpc_step);
		goto out;
	}

	/*
	 * Activation payload: "<YLIC1-license>[ mode=1|2 hard_limit=420..480 siop_lock=0|1]"
	 * Extract first whitespace-delimited token as the license code.
	 */
	tok_len = 0;
	while (tok_len < trimmed_len && !yucca_is_ascii_space(ctx->kbuf[tok_len]))
		tok_len++;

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
					   ctx->kbuf, tok_len, ctx)) {
		pr_warn("yucca_fast_charge: rejected activation (valid YuccaSettings hardware license required)\n");
		ret = -EACCES;
		goto out;
	}

	cfg.mode = atomic_read(&yucca_fc_mode);
	cfg.hard_limit = atomic_read(&yucca_fc_hard_limit);
	cfg.siop_lock = atomic_read(&yucca_fc_siop_lock);
	cfg.dc_step = atomic_read(&yucca_fc_dc_step);
	cfg.wpc_step = atomic_read(&yucca_fc_wpc_step);
	if (tok_len < trimmed_len)
		yucca_fc_parse_cfg_tokens(ctx->kbuf + tok_len, trimmed_len - tok_len, &cfg);
	yucca_fc_apply_cfg(&cfg);

	yucca_fc_seed_charging_state();
	yucca_fc_ic_gov_reset();
	atomic_set(&yucca_fc_enabled, 1);
	yucca_fc_dc_ram_sync(true);
	yucca_fc_qi2_mpp_set(cfg.wpc_step != 0);
#ifdef CONFIG_KRETPROBES
	mutex_lock(&yucca_fc_lock);
	yucca_fc_attach_locked();
	mutex_unlock(&yucca_fc_lock);
#endif
	pr_info("yucca_fast_charge: enabled=1 v3.4 (abi=%d mode=%d hard_limit=%d siop_lock=%d dc_step=%d wpc_step=%d charging=%d dc_ram=%d)\n",
		YUCCA_FC_VERSION, cfg.mode, cfg.hard_limit, cfg.siop_lock, cfg.dc_step, cfg.wpc_step,
		atomic_read(&yucca_fc_charging), atomic_read(&yucca_fc_dc_ram_patched));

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

static const struct proc_ops yucca_fc_stat_ops = {
	.proc_open    = yucca_fc_stat_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int __init yucca_fast_charge_init(void)
{
	yucca_fc_capture_em_did();
	yucca_fc_capture_dt_caps();

	if (!proc_create(YUCCA_FC_PROC_NAME, 0600, NULL, &yucca_fc_proc_ops))
		pr_warn("yucca_fast_charge: failed to create /proc/%s\n",
			YUCCA_FC_PROC_NAME);
	if (!proc_create(YUCCA_FC_STAT_PROC_NAME, 0400, NULL, &yucca_fc_stat_ops))
		pr_warn("yucca_fast_charge: failed to create /proc/%s\n",
			YUCCA_FC_STAT_PROC_NAME);

	if (power_supply_reg_notifier(&yucca_fc_psy_nb) != 0)
		pr_warn("yucca_fast_charge: failed to register power_supply notifier\n");

#ifdef CONFIG_KRETPROBES
	register_module_notifier(&yucca_fc_nb);
#endif
	pr_info("yucca_fast_charge: initialized v3.4 (abi=%d default=0, unloaded; IC-Full60C/Bal59C+ARM64-DC-RAM-lock+VOTER_CHG_TEMP+DCFV+SIOP+WPC+DT)\n",
		YUCCA_FC_VERSION);
	return 0;
}

late_initcall(yucca_fast_charge_init);

#endif /* __KERNEL__ */
