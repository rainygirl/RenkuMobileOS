/* fbthumb STEP: x2r10g10b10 frame (stride 1136, 1125 x 2067) on stdin to a
   STEP-times smaller 8-bit RGB PPM on stdout (each output pixel the average
   of a STEP x STEP block). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
int main(int argc, char** argv)
{
	int step = argc > 1 ? atoi(argv[1]) : 4;
	const int W = 1125, H = 2067, STRIDE = 1136;
	int ow = W / step, oh = H / step;
	uint32_t* row = malloc(STRIDE * 4);
	unsigned* acc = calloc(ow * 3, sizeof(unsigned));
	printf("P6\n%d %d\n255\n", ow, oh);
	unsigned char* out = malloc(ow * 3);
	for (int y = 0; y < oh * step; y++) {
		if (fread(row, 4, STRIDE, stdin) != STRIDE) return 1;
		for (int x = 0; x < ow * step; x++) {
			uint32_t p = row[x];
			unsigned* a = acc + (x / step) * 3;
			a[0] += (p >> 20) & 0x3ff; a[1] += (p >> 10) & 0x3ff; a[2] += p & 0x3ff;
		}
		if (y % step == step - 1) {
			for (int i = 0; i < ow * 3; i++) { out[i] = acc[i] / (step * step) >> 2; acc[i] = 0; }
			fwrite(out, 3, ow, stdout);
		}
	}
	return 0;
}
