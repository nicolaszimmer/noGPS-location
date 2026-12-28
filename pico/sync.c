/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "sync.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef PICO_ON_DEVICE
#include "pico.h"
#define FAST(name) __not_in_flash_func(name)	/* from memory: the flash is slower */
#else
#define FAST(name) name
#endif

enum { half = 5100,		/* values in 5 ms */
       symbol = 68,		/* in a symbol without its cyclic prefix */
       lags = sync_values - symbol + 1, blocks = 8, first_block = 20 };
#define TURN 6.283185307179586

static int32_t ref[symbol / 2 + 1][4];		/* the PSS of roots 25 and 29, each I and Q, up to 7; 34 is 29's mirror image */
static int16_t sine[1024 + 256];		/* 1024 steps a turn, up to 1023 */
static int16_t wave[symbol][2];			/* cosine and sine, a turn in a symbol */

/* The search. A map says how well each PSS matches at each place in the 5 ms, the noise's spread in a record counting 8, 4 or 2 (unit). Eight of them, one after the other
 * in time: so they can still be shifted against each other if the crystal is a little different from what was thought. */
static uint16_t seen[half];
static int block_records, per_block, block, unit;
static double middle[blocks], slow_now;		/* middle: sum of the block's times */
static int counted[blocks];
static uint32_t first_us, last_us;
static bool started;

/* The check: the tones of each record's PSS, already divided by what was sent, and SSS */
struct tones { int16_t p[62][2], s[62][2]; uint32_t us; bool odd; };

/* The two largest pieces are one, which something else can have when nothing is being searched */
static struct { int8_t map[blocks][3][half]; struct tones kept[check_records]; } large;
#define map large.map
#define kept large.kept
void *sync_room(int *bytes) { return *bytes = (int)sizeof(large), &large; }
static struct sync_place checked;
static int records;

static const uint8_t roots[3] = {25, 29, 34};
static int tone(int n) { return n < 31 ? n - 31 : n - 30; }
static int32_t cosine(uint32_t a) { return sine[(a & 1023) + 256]; }
static int32_t sinus(uint32_t a) { return sine[a & 1023]; }

static float pss_angle(int root, int n)		/* in turns */
{
	const int e = n < 31 ? n * (n + 1) : (n + 1) * (n + 2);
	return -(float)((roots[root] * e) % 126) / 126;
}

void sync_init(void)
{
	for (int k = 0; k < 1024 + 256; k++) sine[k] = (int16_t)lround(1023 * sin(TURN * k / 1024));
	for (int k = 0; k < symbol; k++) wave[k][0] = (int16_t)lround(1023 * cos(TURN * k / symbol)), wave[k][1] = (int16_t)lround(1023 * sin(TURN * k / symbol));
	for (int r = 0; r < 2; r++) {
		float s[symbol / 2 + 1][2], top = 0;
		for (int m = 0; m <= symbol / 2; m++) {
			s[m][0] = s[m][1] = 0;
			for (int n = 0; n < 62; n++) {
				const float x = (float)tone(n) / symbol * (float)(TURN / 2), pass = sinf(x) / x;	/* the triangle's response */
				const float a = (float)TURN * (pss_angle(r, n) + (float)(tone(n) * m % symbol) / symbol);
				s[m][0] += pass * pass * cosf(a), s[m][1] += pass * pass * sinf(a);
			}
			top = fmaxf(top, fmaxf(fabsf(s[m][0]), fabsf(s[m][1])));
		}
		for (int m = 0; m <= symbol / 2; m++)
			for (int p = 0; p < 2; p++) ref[m][2 * r + p] = (int32_t)lroundf(7 * s[m][p] / top);
	}
}

/* ---- the chip's own tones ---- */

/* A tone within the 1 MHz hardly disturbs the search, which goes by the time in the 5 ms. But in the check it is the same in all records, as the
 * cell is. So lines that stand out from the average spectrum of some records are taken out of every record. */
enum { points = 512, most_own = 4 };
static uint32_t own[most_own], moved;		/* 2^32 is a turn from one value to the next */
static int owns, heard;
static int32_t turn_then;
static float spectrum[points];

void tones_begin(void) { memset(spectrum, 0, sizeof(spectrum)), owns = heard = 0, moved = 0; }

void tones_for(int32_t turn)
{
	if (!owns) turn_then = turn;	/* still looking for them */
	moved = ((uint32_t)turn - (uint32_t)turn_then) * sync_step;
}


void FAST(tones_add)(const int8_t *iq, uint32_t began_us)
{
	static int32_t x[points][2];
	(void)began_us;
	memset(x, 0, sizeof(x));
	for (int k = 0; k < sync_values; k++) {
		const int32_t w = 1023 - cosine((uint32_t)(k * 1024 / sync_values));	/* keeps lines narrow */
		int to = 0;
		for (int b = 0; b < 9; b++) to |= (k >> b & 1) << (8 - b);
		x[to][0] = iq[2 * k] * w >> 4, x[to][1] = iq[2 * k + 1] * w >> 4;
	}
	for (int size = 1; size < points; size *= 2)
		for (int j = 0; j < size; j++) {
			const uint32_t a = (uint32_t)(j * (512 / size));
			const int32_t c = cosine(a), s = sinus(a);
			for (int i = j; i < points; i += 2 * size) {
				int32_t *u = x[i], *v = x[i + size];
				const int32_t re = (v[0] * c + v[1] * s) >> 10, im = (v[1] * c - v[0] * s) >> 10;
				v[0] = (u[0] - re) >> 1, v[1] = (u[1] - im) >> 1, u[0] = (u[0] + re) >> 1, u[1] = (u[1] + im) >> 1;
			}
		}
	for (int k = 0; k < points; k++) spectrum[k] += (float)(x[k][0] * x[k][0] + x[k][1] * x[k][1]);
	heard++;
}

int tones_find(void)
{
	const float stands_out = 1 + 8 / sqrtf((float)(heard + 1));	/* the average scatters */
	for (owns = 0; owns < most_own; owns++) {
		int best = -1;
		float top = 0;
		for (int k = 0; k < points; k++) {
			float beside = 0;
			for (int d = 5; d <= 8; d++) beside += (spectrum[(k + d) % points] + spectrum[(k + points - d) % points]) / 8;
			if (spectrum[k] > stands_out * beside && spectrum[k] > top) top = spectrum[k], best = k;
		}
		if (best < 0) break;
		/* Between two points, by how strong the neighbours are: near its top a line looks like a bell */
		const float low = logf(spectrum[(best + points - 1) % points] + 1e-9f), high = logf(spectrum[(best + 1) % points] + 1e-9f), mid = logf(top);
		const float off = fmaxf(-0.5f, fminf(0.5f, 0.5f * (low - high) / (low - 2 * mid + high)));
		own[owns] = (uint32_t)(int32_t)lroundf(((float)best + off) * 256) * (uint32_t)(1ull << 32 >> 17);
		for (int d = -4; d <= 4; d++) spectrum[(best + d + points) % points] = 0;
	}
	return owns;
}

/* Out of this record: what it holds of each tone */
static void FAST(cut)(int8_t *iq, int values)
{
	for (int t = 0; t < owns; t++) {
		const uint32_t each = own[t] + moved;
		int32_t re = 0, im = 0;
		uint32_t a = 0;
		for (int k = 0; k < values; k++, a += each) {
			const int32_t c = cosine(a >> 22), s = sinus(a >> 22), i = iq[2 * k], q = iq[2 * k + 1];
			re += i * c + q * s, im += q * c - i * s;
		}
		re /= values, im /= values, a = 0;		/* 1023 times as much */
		for (int k = 0; k < values; k++, a += each) {
			const int32_t c = cosine(a >> 22), s = sinus(a >> 22);
			const int32_t i = iq[2 * k] - ((re * c - im * s + (1 << 19)) >> 20), q = iq[2 * k + 1] - ((re * s + im * c + (1 << 19)) >> 20);
			iq[2 * k] = (int8_t)(i > 127 ? 127 : i < -127 ? -127 : i), iq[2 * k + 1] = (int8_t)(q > 127 ? 127 : q < -127 ? -127 : q);
		}
	}
}

/* ---- the search ---- */

void sync_begin(double slow, bool together)
{
	memset(map, 0, sizeof(map)), memset(seen, 0, sizeof(seen));
	memset(middle, 0, sizeof(middle)), memset(counted, 0, sizeof(counted));
	block_records = block = 0, per_block = together ? 8 : first_block, unit = together ? 2 : 8, slow_now = slow, started = false;
}

static uint32_t root_of(uint32_t x)
{
	uint32_t r = 0;
	for (uint32_t bit = 1u << 30; bit; bit >>= 2) {
		if (x >= r + bit) x -= r + bit, r = (r >> 1) + bit;
		else r >>= 1;
	}
	return r;
}

/* The three PSS against the values from x on. A PSS is the same forwards and backwards, so values that are as far from its middle go together.
 * And I and Q go through each multiplication together, Q in the upper half of the word: up to 63 each, times 2 times 7 times 34, that fits. */
static void FAST(match)(const int32_t *x, int32_t c[3][2])
{
	const int32_t *y = x + symbol, *p = ref[0], *const end = ref[symbol / 2];
	int32_t v = *x++, a = v * p[0], b = v * p[1], d = v * p[2], e = v * p[3];
	for (p += 4; p != end; p += 4) {
		v = *x++ + *--y;
		a += v * p[0], b += v * p[1], d += v * p[2], e += v * p[3];
	}
	v = *x, a += v * p[0], b += v * p[1], d += v * p[2], e += v * p[3];
#define I(w) (int16_t)(w)
#define Q(w) (((w) - (int16_t)(w)) >> 16)
	c[0][0] = I(a) + Q(b), c[0][1] = Q(a) - I(b);
	c[1][0] = I(d) + Q(e), c[1][1] = Q(d) - I(e);
	c[2][0] = I(d) - Q(e), c[2][1] = Q(d) + I(e);
#undef I
#undef Q
}

static void FAST(add_to)(int8_t *line, int at, const uint16_t *v, uint32_t mean, uint32_t gain, int32_t limit)
{
	for (int l = 0; l < lags; l++) {
		int32_t z = (((int32_t)v[l] - (int32_t)mean) * (int32_t)gain + 512) >> 10;
		if (z > limit) z = limit;	/* a disturbance counts no more than this */
		z += line[at];
		line[at] = (int8_t)(z > 127 ? 127 : z < -127 ? -127 : z);
		if (++at == half) at = 0;
	}
}

/* All maps are full: two become one, so half of them are free again. With four times the records the noise grows to twice: then all counts half. */
static void halve(void)
{
	per_block *= 2;
	const int less = unit > 2 && (per_block == 80 || per_block == 320);
	unit >>= less;
	for (int b = 0; b < blocks; b += 2) {
		for (int r = 0; r < 3; r++)
			for (int k = 0; k < half; k++) {
				const int z = (map[b][r][k] + map[b + 1][r][k]) >> less;
				map[b / 2][r][k] = (int8_t)(z > 127 ? 127 : z < -127 ? -127 : z);
			}
		middle[b / 2] = middle[b] + middle[b + 1], counted[b / 2] = counted[b] + counted[b + 1];
	}
	block = blocks / 2;
	for (int b = block; b < blocks; b++) memset(map[b], 0, sizeof(map[b])), middle[b] = 0, counted[b] = 0;
}

/* When something was, in values since the first record, if the crystal is as thought */
static double values_at(uint32_t us, double slow) { return (us - first_us) * SYNC_PER_US / (1 + slow); }

void FAST(sync_add)(const int8_t *iq, uint32_t begin_us)
{
	static uint16_t v[3][lags], power[sync_values];
	static int32_t x[sync_values];
	static int8_t clean[2 * sync_values];
	uint32_t energy = 0, sum[3] = {0}, squares[3] = {0};
	if (!started) first_us = begin_us, started = true;
	last_us = begin_us;
	memcpy(clean, iq, sizeof(clean)), cut(clean, sync_values), iq = clean;
	const double t = values_at(begin_us, slow_now);
	const int at = (int)((uint32_t)(t + 0.5) % half);
	for (int k = 0; k < sync_values; k++) {
		const int32_t i = iq[2 * k] >> 1, q = iq[2 * k + 1] >> 1;
		x[k] = (int32_t)((uint32_t)q << 16) + i, power[k] = (uint16_t)(i * i + q * q);
	}
	for (int m = 0; m < symbol; m++) energy += power[m];
	for (int l = 0; l < lags; l++) {
		int32_t c[3][2];
		match(x + l, c);
		const uint32_t e = (energy >> 2) + 1;
		for (int r = 0; r < 3; r++) {
			const int32_t re = c[r][0], im = c[r][1];
			uint32_t z = (uint32_t)(re * re + im * im) / e;
			if (z > 3000) z = 3000;
			v[r][l] = (uint16_t)z, sum[r] += z, squares[r] += z * z;
		}
		if (l + symbol < sync_values) energy += (uint32_t)power[l + symbol] - power[l];
	}
	if (block_records == per_block) {
		block_records = 0;
		if (++block == blocks) halve();
	}
	block_records++, counted[block]++, middle[block] += t;
	for (int r = 0; r < 3; r++) {
		const uint32_t mean = sum[r] / lags, spread = root_of(squares[r] / lags - mean * mean) + 1;
		add_to(map[block][r], at, v[r], mean, ((uint32_t)unit << 10) / spread, 6 * unit);
	}
	for (int l = 0, b = at; l < lags; l++) {
		seen[b]++;
		if (++b == half) b = 0;
	}
}

/* All maps on top of each other, the later ones further along the more the crystal is off */
static void FAST(pile)(int root, const int shift[blocks], int used, int16_t *sum)
{
	memset(sum, 0, half * sizeof(*sum));
	for (int b = 0; b < used; b++) {
		const int8_t *line = map[b][root];
		int k = (shift[b] % half + half) % half;
		for (int i = 0; i < half; i++) {
			sum[i] = (int16_t)(sum[i] + line[k]);
			if (++k == half) k = 0;
		}
	}
}

/* The best place, but for those within 4 of one to leave out */
static int FAST(best_of)(const int16_t *sum, int out, uint32_t *top, uint32_t *top_seen)
{
	int best = -1;
	for (int i = 0; i < half; i++) {
		const int j = i + 1 == half ? 0 : i + 1;
		const int32_t z = sum[i] + sum[j];
		const uint32_t k = (uint32_t)seen[i] + seen[j];
		if (z <= 0 || k < 8) continue;
		if ((uint32_t)(z * z) / k * 16 + ((uint32_t)(z * z) % k * 16) / k <= *top) continue;
		if (out >= 0) {
			const int d = (i - out + half) % half;
			if (d <= 4 || d >= half - 4) continue;
		}
		*top = (uint32_t)(z * z) / k * 16 + ((uint32_t)(z * z) % k * 16) / k, *top_seen = k, best = i;
	}
	return best;
}

enum { most_steps = 40 };

/* The crystal from all steps that match nearly as well as the best: their middle */
static double middle_step(const uint32_t top[2 * most_steps + 1], int steps, int best)
{
	const float low = 0.75f * (float)top[best + steps];
	float all = 0, sum = 0;
	int from = best, to = best;
	while (from > -steps && (float)top[from - 1 + steps] > low) from--;
	while (to < steps && (float)top[to + 1 + steps] > low) to++;
	for (int s = from; s <= to; s++) all += (float)top[s + steps] - low, sum += (float)s * ((float)top[s + steps] - low);
	return all > 0 ? (double)(sum / all) : best;
}

int sync_find(struct sync_place *out, int most, double unsure)
{
	static int16_t sum[half];
	static uint32_t tops[2 * most_steps + 1];
	const int used = counted[block] ? block + 1 : block;
	const double lasts = values_at(last_us, slow_now), mid = lasts / 2;
	int n = 0, steps = (int)ceil(lasts * unsure);
	if (used < 1 || lasts < 1) return 0;
	if (steps > most_steps) steps = most_steps;
	for (int root = 0; root < 3; root++) {
		int at = -1, step = 0, shift[blocks];
		uint32_t top = 0, k = 0;
		for (int s = -steps; s <= steps; s++) {
			for (int b = 0; b < used; b++) shift[b] = (int)lround(s * (middle[b] / counted[b] - mid) / lasts);
			pile(root, shift, used, sum);
			uint32_t own = 0;
			const int here = best_of(sum, -1, &own, &k);
			if (own > top) at = here, step = s, top = own;
			tops[s + steps] = own;
		}
		for (int again = 0; again < 2 && at >= 0; again++) {
			const double off = (again ? step : middle_step(tops, steps, step)) / lasts;
			struct sync_place p = {.root = root, .score = sqrtf((float)top / 16) / (float)unit, .slow = (1 + slow_now) * (1 + off) - 1};
			const double us = (1 + slow_now) / SYNC_PER_US;	/* of the chip for a value */
			/* One is the first value's number in a record: the one before it is thrown away */
			p.first_us = (at + 1.5 + half * floor((mid - at) / half)) * us, p.period_us = half * (1 + off) * us, p.sure_us = mid * us;
			int place = n < most ? n : most;
			while (place > 0 && out[place - 1].score < p.score) {
				if (place < most) out[place] = out[place - 1];
				place--;
			}
			if (place < most) out[place] = p, n += n < most;
			if (again) break;
			/* A second cell may have the same root */
			for (int b = 0; b < used; b++) shift[b] = (int)lround(step * (middle[b] / counted[b] - mid) / lasts);
			pile(root, shift, used, sum);
			top = 0, at = best_of(sum, at, &top, &k);
		}
	}
	return n;
}

/* ---- the check ---- */

enum { lead = 87, early = 2 };	/* values before the PSS; how much earlier its tones are taken, still within the cyclic prefix */

static int32_t proof[3][2][62][2];	/* all SSS so far against the channel of each PSS, for both halves of the frame */
static float expected[3][2][62];	/* and what a single cell would have given there, by its PSS */

static bool beside[3];			/* the other PSS that come at nearly the same moment, and by how much later, in tenths of a value */
static int beside_late[3];

void check_beside(int root, double late_us)
{
	if (!beside[root]) beside[root] = true, beside_late[root] = (int)lround(late_us * SYNC_PER_US * 10);	/* the first is the clearest */
}

void check_begin(const struct sync_place *place) { memset(beside, 0, sizeof(beside)), checked = *place, records = 0, memset(proof, 0, sizeof(proof)), memset(expected, 0, sizeof(expected)); }

static int last_half;		/* of the frame, asked for */

/* Every record holds one PSS and the SSS before it. The two halves of a frame have different SSS: both have to come. */
uint32_t check_when(uint32_t earliest_us)
{
	const double t = earliest_us - first_us + lead / SYNC_PER_US + 1;
	double n = ceil((t - checked.first_us) / checked.period_us);
	if (((long long)n & 1) == last_half) n++;
	last_half = (long long)n & 1;
	return first_us + (uint32_t)(checked.first_us + n * checked.period_us - lead / SYNC_PER_US);
}

static void FAST(tones)(const int8_t *x, int16_t y[62][2])
{
	for (int n = 0; n < 62; n++) {
		const int f = (tone(n) + symbol) % symbol;
		int32_t re = 0, im = 0;
		for (int m = 0, a = 0; m < symbol; m++) {
			const int32_t c = wave[a][0], s = wave[a][1], i = x[2 * m], q = x[2 * m + 1];
			re += i * c + q * s, im += q * c - i * s;
			if ((a += f) >= symbol) a -= symbol;
		}
		y[n][0] = (int16_t)(re >> 10), y[n][1] = (int16_t)(im >> 10);
	}
}

/* How far each tone turns in that many values (in 1/65536); 2^32 is a whole turn */
static uint32_t per_tone(int32_t values) { return (uint32_t)(values * (65536 / symbol)) + (uint32_t)(values * (65536 % symbol) / symbol); }
#define EACH_TONE(k, angle, step) (int k = 0, angle = -31 * (int32_t)(step); k < 62; angle = (int32_t)((uint32_t)angle + (step) * (k == 30 ? 2 : 1)), k++)

/* Turns tones as if they came earlier by that many values (in 1/65536) */
static void turn_by(int16_t y[62][2], int32_t values)
{
	const uint32_t step = per_tone(values);
	for EACH_TONE(k, angle, step) {
		const uint32_t a = (uint32_t)angle >> 22;
		const int32_t c = cosine(a), s = sinus(a), re = y[k][0], im = y[k][1];
		y[k][0] = (int16_t)((re * c - im * s) >> 10), y[k][1] = (int16_t)((re * s + im * c) >> 10);
	}
}

void check_add(const int8_t *iq, uint32_t begin_us)
{
	if (records == check_records) return;
	const double us = begin_us - first_us, n = round((us + lead / SYNC_PER_US - checked.first_us) / checked.period_us);
	const double at = (checked.first_us + n * checked.period_us - us) * SYNC_PER_US / (1 + checked.slow) - 1;	/* the PSS among the values */
	const int from = (int)lround(at) - early;
	static int8_t clean[2 * check_values];
	if (from < 73 || from + symbol > check_values) return;		/* came too late */
	memcpy(clean, iq, sizeof(clean)), cut(clean, check_values), iq = clean;
	tones(iq + 2 * from, kept[records].p), tones(iq + 2 * (from - 73), kept[records].s);
	const int32_t off = (int32_t)lround((at - from) * 65536);
	turn_by(kept[records].p, off), turn_by(kept[records].s, off + (int32_t)(0.21875 * 65536));	/* the SSS begins 72.78 values earlier, not 73 */
	for (int k = 0; k < 62; k++) {
		const uint32_t a = (uint32_t)lroundf(pss_angle(checked.root, k) * 1024);
		int16_t *y = kept[records].p[k];
		const int32_t c = cosine(a), s = sinus(a), re = y[0], im = y[1];
		y[0] = (int16_t)((re * c + im * s) >> 10), y[1] = (int16_t)((im * c - re * s) >> 10);
	}
	kept[records].us = (uint32_t)us, kept[records++].odd = (long long)n & 1;
}

static void sss_values(int nid1, int nid2, bool second, int8_t d[62])
{
	static int8_t s[31], c[31], z[31];
	if (!s[0]) {
		bool x[3][31] = {{0, 0, 0, 0, 1}, {0, 0, 0, 0, 1}, {0, 0, 0, 0, 1}};
		for (int i = 0; i + 5 < 31; i++)
			x[0][i + 5] = x[0][i + 2] ^ x[0][i], x[1][i + 5] = x[1][i + 3] ^ x[1][i], x[2][i + 5] = x[2][i + 4] ^ x[2][i + 2] ^ x[2][i + 1] ^ x[2][i];
		for (int i = 0; i < 31; i++) s[i] = 1 - 2 * x[0][i], c[i] = 1 - 2 * x[1][i], z[i] = 1 - 2 * x[2][i];
	}
	const int p = nid1 / 30, q = (nid1 + p * (p + 1) / 2) / 30, m = nid1 + q * (q + 1) / 2, m0 = m % 31, m1 = (m0 + m / 31 + 1) % 31;
	const int a = second ? m1 : m0, b = second ? m0 : m1;
	for (int n = 0; n < 31; n++) {
		d[2 * n] = (int8_t)(s[(n + a) % 31] * c[(n + nid2) % 31]);
		d[2 * n + 1] = (int8_t)(s[(n + b) % 31] * c[(n + nid2 + 3) % 31] * z[(n + a % 8) % 31]);
	}
}

#define SEEN 3.6f	/* the SSS of a cell that is taken out for the others */

/* The channel is the same in all records but for a turn and a fraction of a value: the chip's clock only counts whole microseconds. So all PSS
 * together tell the channel, and all SSS add up against it. */
enum { shifts = 25, far = 80, fine = 6554 };	/* both ways, a tenth of a value; before it is known when the signals come */

static float FAST(line_up)(const int16_t y[62][2], int32_t (*h)[2], int *shift, int32_t turn[2], int from, int to, int step)
{
	static int32_t q[62][2];
	float top = -1;
	for (int k = 0; k < 62; k++) {
		const int32_t re = y[k][0], im = y[k][1], a = h ? h[k][0] : 1024, b = h ? h[k][1] : 0;
		q[k][0] = (re * a + im * b) >> 10, q[k][1] = (im * a - re * b) >> 10;
	}
	for (int d = from; d <= to; d += step) {
		int32_t re = 0, im = 0;
		const uint32_t each = per_tone(d * fine);
		for EACH_TONE(k, angle, each) {
			const uint32_t a = (uint32_t)angle >> 22;
			const int32_t c = cosine(a), s = sinus(a);
			re += (q[k][0] * c - q[k][1] * s) >> 6, im += (q[k][0] * s + q[k][1] * c) >> 6;
		}
		const float power = (float)re * (float)re + (float)im * (float)im;
		if (power > top) {
			const float size = sqrtf(power) + 1e-9f;
			top = power, *shift = d, turn[0] = lroundf(1023 * (float)re / size), turn[1] = lroundf(-1023 * (float)im / size);
		}
	}
	return top;
}

static void add_turned(const int16_t y[62][2], int shift, const int32_t turn[2], int32_t (*sum)[2])
{
	const uint32_t step = per_tone(shift * fine);
	for EACH_TONE(k, angle, step) {
		const uint32_t a = (uint32_t)angle >> 22;
		const int32_t c = cosine(a), s = sinus(a);
		const int32_t re = (y[k][0] * c - y[k][1] * s) >> 10, im = (y[k][0] * s + y[k][1] * c) >> 10;
		sum[k][0] += (re * turn[0] - im * turn[1]) >> 10, sum[k][1] += (re * turn[1] + im * turn[0]) >> 10;
	}
}

/* To 1023 at most */
static void level_out(int32_t (*h)[2])
{
	int32_t top = 1;
	for (int k = 0; k < 62; k++)
		for (int p = 0; p < 2; p++) if (abs(h[k][p]) > top) top = abs(h[k][p]);
	for (int k = 0; k < 62; k++)
		for (int p = 0; p < 2; p++) h[k][p] = (int32_t)((float)h[k][p] * 1023 / (float)top);
}

/* static: the Pico has 4 KB for the stack */
static int32_t channel[62][2], smooth[62][2];
static float alone_in[3][62][2];	/* the channel of each PSS without the other two */

/* All three PSS against one of them */
static const float (*against(int root))[62][2]
{
	static float other[3][3][62][2];
	static bool made;
	for (int a = 0; a < 3 && !made; a++)
		for (int r = 0; r < 3; r++)
			for (int k = 0; k < 62; k++) {
				const float t = (float)TURN * (pss_angle(r, k) - pss_angle(a, k));
				other[a][r][k][0] = cosf(t), other[a][r][k][1] = sinf(t);
			}
	made = true;
	return other[root];
}

/* Cells in step with each other send their PSS at the same moment. All three PSS are known and a channel changes little from tone to tone: so
 * what comes together can be told apart. */
static void separate(int root)
{
	enum { near = 4, rounds = 4 };
	static float left[62][2], one[62][2];
	static float part[2 * near + 2];		/* 1 / n: the Pico divides slowly */
	const float (*const other)[62][2] = against(root);
	if (!part[1]) for (int n = 1; n < 2 * near + 2; n++) part[n] = 1 / (float)n;
	memset(alone_in, 0, sizeof(alone_in));
	for (int k = 0; k < 62; k++) left[k][0] = (float)channel[k][0], left[k][1] = (float)channel[k][1];
	for (int round = 0; round < rounds; round++)
		for (int i = 0; i < 3; i++) {
			const int r = (root + i) % 3;
			float (*const h)[2] = alone_in[r], re = 0, im = 0;
			int n = 0;
			for (int k = 0; k < 62; k++) {
				const float c = other[r][k][0], d = other[r][k][1];
				left[k][0] += h[k][0] * c - h[k][1] * d, left[k][1] += h[k][0] * d + h[k][1] * c;
				one[k][0] = left[k][0] * c + left[k][1] * d, one[k][1] = left[k][1] * c - left[k][0] * d;
			}
			for (int k = -near; k < 62; k++) {
				if (k + near < 62) re += one[k + near][0], im += one[k + near][1], n++;
				if (k - near - 1 >= 0) re -= one[k - near - 1][0], im -= one[k - near - 1][1], n--;
				if (k >= 0) h[k][0] = re * part[n], h[k][1] = im * part[n];
			}
			for (int k = 0; k < 62; k++) {
				const float c = other[r][k][0], d = other[r][k][1];
				left[k][0] -= h[k][0] * c - h[k][1] * d, left[k][1] -= h[k][0] * d + h[k][1] * c;
			}
		}
}
static int shift[check_records];

/* A record's PSS against another one than the place's */
static const int16_t (*seen_by(int i, int root))[2]
{
	static int16_t y[62][2];
	static int16_t turned[3][62][2];
	static int made_for = -1;
	if (root == checked.root) return kept[i].p;
	if (made_for != checked.root) {
		for (int r = 0; r < 3; r++) for (int k = 0; k < 62; k++) for (int p = 0; p < 2; p++) turned[r][k][p] = (int16_t)lroundf(1023 * against(checked.root)[r][k][p]);
		made_for = checked.root;
	}
	for (int k = 0; k < 62; k++) {
		const int32_t c = turned[root][k][0], d = turned[root][k][1], re = kept[i].p[k][0], im = kept[i].p[k][1];
		y[k][0] = (int16_t)((re * c + im * d) >> 10), y[k][1] = (int16_t)((im * c - re * d) >> 10);
	}
	return y;
}

/* The channel of one PSS, and how much later than expected each record's signals came. Returns the average of that, in tenths of a value. Cells of
 * different stations drift against each other in phase, so each needs this for itself. */
static float align(int root, int middle, int reach)
{
	static int32_t next[62][2];
	static int16_t mean[62][2];
	int32_t turn[2] = {1023, 0};
	int first = 0, all = 0;
	float top = -1, sum = 0;
	for (int i = 0; i < records; i++) {
		const float p = line_up(seen_by(i, root), NULL, &shift[i], turn, middle - reach, middle + reach, 2);
		if (p > top) top = p, first = i;
	}
	/* Begin with the clearest record */
	line_up(seen_by(first, root), NULL, &shift[first], turn, middle - reach, middle + reach, 2);
	memset(channel, 0, sizeof(channel)), add_turned(seen_by(first, root), shift[first], turn, channel);
	for (int again = 0; again < 5; again++) {
		memset(next, 0, sizeof(next)), level_out(channel);
		if (again < 2) {	/* quickly: the average over some tones */
			int32_t re = 0, im = 0;
			for (int k = -4; k < 62; k++) {
				if (k + 4 < 62) re += channel[k + 4][0], im += channel[k + 4][1];
				if (k >= 5) re -= channel[k - 5][0], im -= channel[k - 5][1];
				if (k >= 0) smooth[k][0] = re, smooth[k][1] = im;
			}
		} else {
			separate(root);
			for (int k = 0; k < 62; k++) for (int p = 0; p < 2; p++) smooth[k][p] = lroundf(alone_in[root][k][p]);
		}
		level_out(smooth);
		for (int i = 0; i < records; i++) {
			const int16_t (*const y)[2] = seen_by(i, root);
			if (again < 2) line_up(y, smooth, &shift[i], turn, middle - reach, middle + reach, 2);
			else line_up(y, smooth, &shift[i], turn, shift[i] - 2, shift[i] + 2, 1);
			add_turned(y, shift[i], turn, next);
		}
		memcpy(channel, next, sizeof(channel));
	}
	for (int i = 0; i < records; i++) sum += (float)shift[i];
	memcpy(next, channel, sizeof(next)), level_out(next);
	for (int k = 0; k < 62; k++) mean[k][0] = (int16_t)next[k][0], mean[k][1] = (int16_t)next[k][1];
	line_up(mean, NULL, &all, turn, -reach, reach, 1);
	return sum / (float)records + (float)all;
}

/* The signals came that much later than expected. How far the place was off before, and how exactly it is known now, in values: that tells the
 * crystal from what adds up over the time between. */
static void correct(float late, double before, double now, double *weight)
{
	double t = 0;
	for (int i = 0; i < records; i++) t += (double)kept[i].us / records;
	const double us = late * 0.1 / SYNC_PER_US, since = t - checked.sure_us;
	const double n = 2 * round((t - checked.first_us) / (2 * checked.period_us));	/* whole frames: the halves stay what they are */
	const double error = (before + now) / fmax(since, 1), w = 1 / (error * error);
	if (since > 1e5) {
		const double off = us / since * w / (w + *weight);
		*weight += w;
		checked.first_us += n * checked.period_us + us, checked.period_us *= 1 + off, checked.slow = (1 + checked.slow) * (1 + off) - 1;
	} else checked.first_us += n * checked.period_us + us;
	checked.sure_us = t;
}

static double crystal_weight;

void check_settle(void)
{
	if (records < 4) return;
	crystal_weight = checked.trust;
	correct(align(checked.root, 0, far), 0.5, 0.15, &crystal_weight);
	records = 0;
}

const struct sync_place *check_place(void) { return &checked; }

/* The SSS that fits best to what has been added up, and how well: its number, how much it stands out, and whether the next one is far behind */
struct guess { int id, half; float sss; bool ahead; };

static struct guess FAST(guess)(const int32_t (*x)[62][2], int root, int not)
{
	float all = 0, best = 0, second = 0;
	struct guess g = {.id = -1};
	for (int id = 0; id < 168; id++) {
		if (id == not) continue;
		int32_t v[2][2][2] = {{{0}}};		/* half of the frame in the records, of the SSS */
		for (int late = 0; late < 2; late++) {
			int8_t s[62];
			sss_values(id, root, late, s);
			for (int o = 0; o < 2; o++)
				for (int k = 0; k < 62; k++) v[o][late][0] += x[o][k][0] * s[k], v[o][late][1] += x[o][k][1] * s[k];
		}
		for (int o = 0; o < 2; o++) {
			const float re = (float)(v[o][0][0] + v[!o][1][0]), im = (float)(v[o][0][1] + v[!o][1][1]), m = re * re + im * im;
			all += m;
			if (m > best) second = best, best = m, g.id = id, g.half = o;
			else if (m > second) second = m;
		}
	}
	g.sss = sqrtf(best / ((all - best) / 335 + 1e-9f)), g.ahead = best > 1.6f * second;
	return g;
}

/* Takes a cell's SSS out: what is left of it against this channel changes little from tone to tone. Returns how strong
 * it was, against what a single cell would have given (one). */
static float take_out(int32_t (*x)[62][2], const struct guess *g, int root, const float (*one)[62])
{
	enum { near = 4 };
	float power = 0;
	for (int o = 0; o < 2; o++) {
		int8_t s[62];
		static int32_t was[62][2];
		int32_t sum[2] = {0, 0}, n = 0;
		sss_values(g->id, root, o != g->half, s);
		for (int k = 0; k < 62; k++) was[k][0] = x[o][k][0] * s[k], was[k][1] = x[o][k][1] * s[k];
		for (int k = -near; k < 62; k++) {
			if (k + near < 62) sum[0] += was[k + near][0], sum[1] += was[k + near][1], n++;
			if (k - near - 1 >= 0) sum[0] -= was[k - near - 1][0], sum[1] -= was[k - near - 1][1], n--;
			if (k < 0) continue;
			const int32_t re = sum[0] / n, im = sum[1] / n;
			x[o][k][0] -= re * s[k], x[o][k][1] -= im * s[k];
			if (one) power += ((float)re * (float)re + (float)im * (float)im) / one[o][k];
		}
	}
	return power;
}

uint32_t sync_began(void) { return first_us; }

void check_find(struct sync_cell out[most_cells], int less)
{
	static int32_t sum[2][62][2], x[2][62][2];
	int32_t turn[2] = {1023, 0};
	float alone = 0;
	const int root = checked.root;
	for (int i = 0; i < most_cells; i++) out[i] = (struct sync_cell){.pci = -1};
	if (records < 8) return;
	/* What they hold altogether */
	for (int k = 0; k < 62; k++) {
		for (int i = 0; i < records; i++) {
			const float re = kept[i].p[k][0], im = kept[i].p[k][1];
			alone += (re * re + im * im) / (float)records;
		}
	}
	int count[2] = {0, 0};
	for (int i = 0; i < records; i++) count[kept[i].odd]++;
	/* Each PSS that shows gets a channel of its own. Those that do not may belong to a cell of the same station: then they keep step with the place's. */
	static float mine[3][62][2];
	float late[3] = {0};
	for (int n = 0; n < 3; n++) {
		const int a = (root + n) % 3;
		if (n && !beside[a]) continue;
		late[a] = align(a, n ? beside_late[a] : 0, shifts) * 0.1f;
		separate(a);
		memset(sum, 0, sizeof(sum));
		for (int i = 0; i < records; i++) line_up(seen_by(i, a), smooth, &shift[i], turn, shift[i] - 1, shift[i] + 1, 1), add_turned(kept[i].s, shift[i], turn, sum[kept[i].odd]);
		for (int r = 0; r < 3; r++) {
			if (r != a && (n || beside[r])) continue;
			float top = 1;
			memcpy(mine[r], alone_in[r], sizeof(mine[r]));
			for (int k = 0; k < 62; k++)
				for (int p = 0; p < 2; p++) top = fmaxf(top, fabsf(mine[r][k][p]));
			for (int k = 0; k < 62; k++) {
				const float c = mine[r][k][0] / top, d = mine[r][k][1] / top;
				for (int o = 0; o < 2; o++) {
					const float re = (float)sum[o][k][0], im = (float)sum[o][k][1];
					proof[r][o][k][0] += lroundf(re * c + im * d), proof[r][o][k][1] += lroundf(im * c - re * d);
					expected[r][o][k] += (float)count[o] / (float)records * top * (c * c + d * d);
				}
			}
		}
	}
	out->late = late[root];
	/* The SSS of the cells in step disturb each other too. Each one recognised is taken out for the others, until nothing changes. */
	struct guess g[3 * twins];
	for (int i = 0; i < 3 * twins; i++) g[i] = (struct guess){.id = -1};
	for (int round = 0; round < 6; round++) {
		bool new = false;
		for (int i = 0; i < 3 * twins; i++) {
			const int r = (root + i) % 3, one = i / 3 * 3 + r, twin = (one + 3) % 6, was = g[one].sss >= SEEN ? g[one].id : -1;
			if (i >= 3 && g[r].sss < SEEN) continue;	/* first the first of each PSS */
			memcpy(x, proof[r], sizeof(x));
			for (int q = 0; q < 3 * twins; q++) if (q != one && g[q].sss >= SEEN) take_out(x, &g[q], q % 3, NULL);
			g[one] = guess((const int32_t (*)[62][2])x, r, g[twin].sss >= SEEN ? g[twin].id : -1);	/* what is left of the one is not the other */
			new |= (g[one].sss >= SEEN ? g[one].id : -1) != was;
		}
		if (!new) break;
	}
	for (int i = 0; i < 3; i++) {
		const int r = (root + i) % 3;
		/* How strong the PSS is, and how much later than the place's: that turns its channel from tone to tone, and then the average over some
		 * tones is too low */
		float own = 0, re = 0, im = 0, part[twins] = {1, 0};
		for (int k = 0; k < 62; k++) {
			const float *h = mine[r][k];
			own += (h[0] * h[0] + h[1] * h[1]) / (float)(records * records);
			if (k && k != 31) re += h[0] * h[-2] + h[1] * h[-1], im += h[1] * h[-2] - h[0] * h[-1];
		}
		const float turned = i && !beside[r] ? fmaxf(-0.5f, fminf(0.5f, atan2f(im, re))) : 0;
		const float later = beside[r] ? late[r] - late[root] : -turned * symbol / (float)TURN;
		if (fabsf(turned) > 0.01f) own *= powf(9 * sinf(turned / 2) / sinf(4.5f * turned), 2);
		/* Two with the same PSS: together it may be weaker than each alone, so their SSS tell how strong they are */
		if (g[r + 3].sss >= SEEN) {
			static float one[2][62];
			float both = 1e-9f;
			for (int o = 0; o < 2; o++) for (int k = 0; k < 62; k++) both += expected[r][o][k];
			for (int o = 0; o < 2; o++) for (int k = 0; k < 62; k++) one[o][k] = fmaxf(expected[r][o][k], both / 2480);	/* a twentieth of the average */
			for (int t = 0; t < twins; t++) {
				memcpy(x, proof[r], sizeof(x));
				for (int q = 0; q < 3 * twins; q++) if (q != 3 * t + r && g[q].sss >= SEEN) take_out(x, &g[q], q % 3, NULL);
				part[t] = take_out(x, &g[3 * t + r], r, (const float (*)[62])one) / both;
			}
		}
		for (int t = 0; t < twins; t++) {
			const struct guess *a = &g[3 * t + r];
			struct sync_cell *c = &out[3 * t + i];
			const float mine = fminf(fmaxf(own * part[t], 1e-4f * alone), alone);
			c->late = out->late + later, c->sss = a->sss, c->second = a->half;
			c->snr_db = 10 * log10f(mine / fmaxf(alone - mine, 1e-3f * alone)), c->level_db = 10 * log10f(mine + 1e-9f) + 6.0206f * (float)less;
			if (a->sss >= 4.5f && a->ahead && fabsf(c->late - (beside[r] ? 0.1f * (float)beside_late[r] : 0)) < (i && !beside[r] ? 5 : 2)) c->pci = 3 * a->id + r;
		}
	}
	if (out->sss >= 4 && fabsf(out->late) < 2) correct(out->late * 10, 0.15, 0.1, &crystal_weight);
	records = 0;
}
