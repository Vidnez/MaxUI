// battery_ring.h: aro de bateria (porcentaje como numero dentro de un aro). Solo calculo de pixeles, sin SDL ni libm:
// lo comparten los overlays de Pico-8 y NDS y GBADS (MaxUI lo lleva en api.c).
//   verde cargando, blanco con bateria, rojo a partir de 20 o menos.
#ifndef BATTERY_RING_H
#define BATTERY_RING_H
#include <stdint.h>

static void BR_color(int pct, int charging, int* r, int* g, int* b) {
	if (charging) { *r = 52; *g = 199; *b = 89; }
	else if (pct <= 20) { *r = 255; *g = 59; *b = 48; }
	else { *r = 255; *g = 255; *b = 255; }
}
static float BR_sqrt(float v) {
	if (v <= 0.0f) return 0.0f;
	float x = (v + 1.0f) * 0.5f;
	for (int i = 0; i < 6; i++) x = 0.5f * (x + v / x);
	return x;
}
static float BR_atan2(float y, float x) {
	float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
	float mx = ax > ay ? ax : ay, mn = ax > ay ? ay : ax;
	if (mx == 0.0f) return 0.0f;
	float a = mn / mx, s = a * a;
	float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
	if (ay > ax) r = 1.57079637f - r;
	if (x < 0) r = 3.14159274f - r;
	if (y < 0) r = -r;
	return r;
}
static float BR_sin(float a) { // a en [0, 2pi]
	const float PI = 3.14159265f;
	if (a > PI) a -= 2.0f * PI;
	float a2 = a * a, t = a, s = a;
	for (int k = 1; k <= 6; k++) { t *= -a2 / ((2 * k) * (2 * k + 1)); s += t; }
	return s;
}
static float BR_cos(float a) { return BR_sin(a + 1.57079633f > 6.28318531f ? a + 1.57079633f - 6.28318531f : a + 1.57079633f); }

// px: D*D pixeles ARGB8888. thick: grosor del aro. Arranca arriba y avanza en sentido horario. 4x4 muestras por pixel.
static void BR_fill(uint32_t* px, int D, int thick, int pct, int cr, int cg, int cb) {
	const float PI2 = 6.28318531f;
	const int N = 4;
	float c0 = D / 2.0f, Ro = D / 2.0f, Ri = Ro - thick, Rm = (Ro + Ri) / 2.0f, cap = thick / 2.0f;
	float a_end = PI2 * pct / 100.0f;
	float sx = c0, sy = c0 - Rm;
	float ex = c0 + Rm * BR_sin(a_end), ey = c0 - Rm * BR_cos(a_end);
	const int tr = 72, tg = 72, tb = 76;
	for (int y = 0; y < D; y++) {
		for (int x = 0; x < D; x++) {
			int n_arc = 0, n_track = 0;
			for (int j = 0; j < N; j++) {
				for (int i = 0; i < N; i++) {
					float fx = x + (i + 0.5f) / N, fy = y + (j + 0.5f) / N;
					float dx = fx - c0, dy = fy - c0;
					float r = BR_sqrt(dx * dx + dy * dy);
					int in_ring = r >= Ri && r <= Ro, arc = 0;
					if (pct > 0) {
						if (in_ring) {
							float th = BR_atan2(dx, -dy);
							if (th < 0) th += PI2;
							if (th <= a_end) arc = 1;
						}
						if (!arc && pct < 100) {
							float d1x = fx - sx, d1y = fy - sy, d2x = fx - ex, d2y = fy - ey;
							if (d1x * d1x + d1y * d1y <= cap * cap || d2x * d2x + d2y * d2y <= cap * cap) arc = 1;
						}
					}
					if (arc) n_arc++;
					else if (in_ring) n_track++;
				}
			}
			int n = n_arc + n_track;
			if (!n) { px[y * D + x] = 0; continue; }
			int R = (cr * n_arc + tr * n_track) / n, G = (cg * n_arc + tg * n_track) / n, B = (cb * n_arc + tb * n_track) / n;
			int A = n * 255 / (N * N);
			px[y * D + x] = ((uint32_t)A << 24) | ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
		}
	}
}
#endif
