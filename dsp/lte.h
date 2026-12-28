/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef LTE_H_
#define LTE_H_
#include <complex.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef float complex cf;

/* One snapshot: n samples at fs, x = I - jQ (the chip's spectrum is mirrored), mean removed. */
struct snap {
	const cf *x;
	int n;
	double fs;
};

/* ---- snaps.c: a file of snapshots and the steps every search begins with ---- */
/* The file: this header (little endian), then snaps x samples words as the chip gives them: I low, Q high, 16 bits. */
struct snap_header {
	char magic[8];		/* "P5LTE1\0\0": I and Q with 16 bits each. "P5LTE2\0\0": the BCM43430A1's words, I in bits 25-13, Q in 12-0 */
	uint32_t samples, snaps;
	double lo_hz, fs_hz;
};
extern struct snap_header snap_hdr;
void snaps_load(const char *path, double fs, bool mirrored);	/* fs 0: the file's. Ends the program on an error */
struct snap snap_get(int i);
void snaps_rate(double fs);	/* the true one, once known */
/* The snapshot moved by -hz. */
void snap_mix(const struct snap *s, double hz, cf *out);
/* To 1 MS/s, max complex samples: sample k is the signal at 1 + shift_us + k us. Their count. */
int snap_decimate(const cf *x, int n, double rate, double shift_us, float *out, int max);
/* The place of a known symbol (62 values) in a 1 MS/s burst at the cell's exact frequency; its metric 0..1. */
float snap_find(const float *x, int n, const float d[62][2], int *at);
/* Where a 1 MS/s burst of at most 2 ms may lie in the cell's frame, from its pilots: the first subframe (0..9) that begins in it,
 * and when. The likeliest places first; lte_pilots tells the right one. */
enum { most_places = 12 };
struct sf_place { double t0_us; int subframe; };
void snap_subframe(const float *x, int n, int pci, int ports, struct sf_place out[most_places]);
/* ---- clean.c ---- */
enum { lines_shown = 8, shape_steps = 20 };
struct lines { int count, bins; double share, khz[lines_shown], db[lines_shown], shape[shape_steps]; };	/* for the report */
struct lines snaps_clean(void);
void lte_fft(cf *x, int n, int sign);	/* n: a power of 2, up to 16384; not scaled */

/* Runs work(0..jobs-1) in processes of their own (the searches keep state in globals); shared memory for their results. */
void run_jobs(int jobs, void (*work)(int job, int jobs, void *arg), void *arg);
void *shared_memory(size_t size);

/* ---- fec.c ---- */
#define LTE_CONV_MAX 80		/* bits, CRC included */
#define LTE_TURBO_MAX 2240
uint32_t lte_crc(const uint8_t *bits, int n, uint32_t poly, int width);
void lte_conv_encode(const uint8_t *bits, int n, uint8_t *d[3]);
/* The 3 n coded bits in the order they leave the circular buffer: stream and index. */
int lte_conv_order(int n, uint8_t *stream, uint8_t *index);
void lte_conv_decode(const float *const llr[3], int n, uint8_t *bits);
/* The code block size for so many bits (CRC included), -1: too many. */
int lte_turbo_size(int bits);
/* c: k bits, fillers (0) first, to d: 3 (k + 4) bits, the three streams in turns. */
void lte_turbo_encode(const uint8_t *c, int k, uint8_t *d);
/* The order the bits of d are sent in for redundancy version rv: once round the circular buffer. place: 3 (k + 4). */
int lte_turbo_order(int k, int filler, int rv, int32_t *place);
/* The same step by step: where the version begins in the circular buffer, and what stands at a place of it (-1: nothing that is sent) */
int lte_turbo_begin(int k, int rv, int *length);
int lte_turbo_at(int k, int filler, int i);
void lte_turbo_mix(int k, int *f1, int *f2);	/* bit i of the second encoder is bit (f1 i + f2 i i) mod k */
/* d: soft bits (> 0: bit 0, 0: not received). True: the CRC agrees. */
bool lte_turbo_decode(const float *d, int k, int filler, uint8_t *c);

/* Useful start of symbol l (normal cyclic prefix) of slot s, in us after the subframe's start. */
static inline double sym_us(int s, int l) { return 500.0 * s + 160.0 / 30.72 + l * (2192.0 / 30.72); }

struct mib {
	int nprb, ports, sfn;
	bool phich_ext;
	int phich_res;		/* 0..3: Ng 1/6, 1/2, 1, 2 */
	unsigned raw;		/* the 24 bits */
	float agree;		/* share of the 480 received bits that match the decoded message */
};

void lte_gold(uint32_t c_init, uint8_t *c, int n);
/* CRS of symbol l in slot ns (0..19): 12 values on the 6 middle resource blocks. */
void lte_crs(int pci, int ns, int l, cf r[12]);
/* First of the CRS subcarriers (k mod 6) of port p in symbol l of slot ns; -1: none there. */
int lte_crs_first(int pci, int p, int ns, int l);
/* PBCH: the 1920 coded and scrambled bits of 24 message bits; the k (0..71) and l of its 240 resource elements. */
void lte_pbch_encode(unsigned mib24, int ports, int pci, uint8_t e[1920]);
int lte_pbch_res(int pci, uint8_t k[240], uint8_t l[240]);

/* The MIB in the snapshot whose subframe 0 starts at t0_us (may be before the snapshot), carrier f_hz off the LO.
 * True: the CRC agrees. */
bool lte_mib(const struct snap *s, double t0_us, double f_hz, int pci, struct mib *out);

/* ---- sib.c: the messages to all phones ---- */
struct sib_cell {
	int pci, nprb, ports, phich_res;
	bool phich_ext, tdd;
};
/* Soft bits of the message collected over several snapshots, by its size. */
struct sib_soft {
	struct { int tbs, times; float d[3 * (LTE_TURBO_MAX + 4)]; } of[3];
};
struct sib_trace {	/* how far the attempts came */
	int tried, dci, combined;
	float pcfich, snr_db;	/* best seen */
};
/* System information in the subframe (0..9 of its frame) that starts at t0_us, all of it inside the snapshot; f_hz: the carrier
 * off the LO. The message's bytes into msg, their count; 0: none. */
int lte_sib(const struct snap *s, double t0_us, int subframe, double f_hz, const struct sib_cell *c, struct sib_soft *soft,
	    struct sib_trace *trace, uint8_t msg[280]);
/* How well the pilots of the cell's whole width fit such a subframe: 0..1, by chance about 0.03 (20 MHz) to 0.1 (3 MHz). */
float lte_pilots(const struct snap *s, double t0_us, int subframe, double f_hz, const struct sib_cell *c);
/* Of a mean of many subframes 5: the strongest block of data against the channel. What is meant for single phones averages out, a message to
 * all stays. */
float lte_sib_left(const struct snap *s, double t0_us, const struct sib_cell *c);
#endif
