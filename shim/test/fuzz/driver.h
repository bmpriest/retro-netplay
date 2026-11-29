/* Without libFuzzer (gcc): a small mutation driver around the same entry
 * point, so `make test` fuzzes everywhere. Seeds come from fuzz_seeds(); each
 * iteration flips, inserts, deletes or splices bytes of one of them. With
 * clang, fuzz.sh builds with -fsanitize=fuzzer and this is not compiled. */
#ifndef FUZZ_DRIVER_H
#define FUZZ_DRIVER_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);
/* Each target: write seed n into buf (cap bytes); return its length, or -1
 * past the last seed. */
int fuzz_seed(int n, uint8_t* buf, size_t cap);

#ifndef FUZZ_LIBFUZZER
static uint64_t fz_state = 0x9e3779b97f4a7c15ull;
static uint32_t fz_rand(void) {
	fz_state ^= fz_state << 13; fz_state ^= fz_state >> 7; fz_state ^= fz_state << 17;
	return (uint32_t)(fz_state >> 16);
}
int main(int argc, char** argv) {
	/* --seeds DIR: write the seeds as files, a corpus for libFuzzer. */
	if (argc > 2 && !strcmp(argv[1], "--seeds")) {
		static uint8_t b[4096];
		for (int i = 0; i < 32; i++) {
			int l = fuzz_seed(i, b, sizeof(b));
			if (l < 0) break;
			char path[512];
			snprintf(path, sizeof(path), "%s/seed%d", argv[2], i);
			FILE* f = fopen(path, "wb");
			if (!f) return 1;
			fwrite(b, 1, (size_t)l, f);
			fclose(f);
		}
		return 0;
	}
	long runs = argc > 1 ? atol(argv[1]) : 200000;
	if (argc > 2) fz_state ^= (uint64_t)atoll(argv[2]);
	enum { CAP = 4096 };
	static uint8_t seeds[32][CAP];
	static size_t seed_len[32];
	int ns = 0;
	for (; ns < 32; ns++) {
		int l = fuzz_seed(ns, seeds[ns], CAP);
		if (l < 0) break;
		seed_len[ns] = (size_t)l;
	}
	for (int i = 0; i < ns; i++) LLVMFuzzerTestOneInput(seeds[i], seed_len[i]);
	static uint8_t buf[CAP];
	for (long r = 0; r < runs; r++) {
		int s = ns ? (int)(fz_rand() % (uint32_t)ns) : 0;
		size_t n = ns ? seed_len[s] : 0;
		if (ns) memcpy(buf, seeds[s], n);
		int edits = 1 + (int)(fz_rand() % 8);
		for (int e = 0; e < edits; e++) {
			uint32_t k = fz_rand() % 6, at = n ? fz_rand() % (uint32_t)n : 0;
			if (k == 0 && n) buf[at] ^= (uint8_t)(1u << (fz_rand() % 8));
			else if (k == 1 && n) buf[at] = (uint8_t)fz_rand();
			else if (k == 2 && n < CAP) { memmove(buf + at + 1, buf + at, n - at); buf[at] = (uint8_t)fz_rand(); n++; }
			else if (k == 3 && n) { memmove(buf + at, buf + at + 1, n - at - 1); n--; }
			else if (k == 4 && n) n = at;   /* truncate */
			else if (k == 5 && ns) {        /* splice another seed's tail */
				int o = (int)(fz_rand() % (uint32_t)ns);
				size_t from = seed_len[o] ? fz_rand() % seed_len[o] : 0, take = seed_len[o] - from;
				if (at + take > CAP) take = CAP - at;
				memcpy(buf + at, seeds[o] + from, take);
				n = at + take;
			}
		}
		LLVMFuzzerTestOneInput(buf, n);
	}
	printf("%ld runs, no crash\n", runs);
	return 0;
}
#endif
#endif
