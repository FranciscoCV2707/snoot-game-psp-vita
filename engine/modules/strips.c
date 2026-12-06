#include "app.h"
#include "img.h"
#include "input.h"
#include "res.h"
#include "special.h"
#include "video.h"

/* Tiras de pantalla completa que se recorren con arriba/abajo. Snoot: `call screen textscroll` del capitulo 4, el chat del
 * telefono, que se lee de abajo hacia arriba como en el original. */
static int strip_first, strip_count, strip_pos;
/* Puerta HD (misma condicion que VN_HD_PORT en engine/app/main.c:41): el movil
 * (imagen "ui textscroll-phone", justo despues de las tiras) se dibuja encima
 * como el original; fuera, las tiras a pantalla completa de siempre. */
#if defined(__PSL1GHT__) || defined(__ORBIS__) || (defined(SCREEN_W) && SCREEN_W >= 1280)
#define STRIPS_HD 1
#else
#define STRIPS_HD 0
#endif

/* Fallback debil para consolas que no implementan estas consultas (ej. PS1): no rompe el enlace. */
__attribute__((weak)) int input_stick_x(void)
{
	return 0;
}
__attribute__((weak)) int input_stick_y(void)
{
	return 0;
}
__attribute__((weak)) int input_touch_down(int *x, int *y)
{
	(void)x;
	(void)y;
	return 0;
}

void strips_setup(int first, int count)
{
	strip_first = first;
	strip_count = count;
}

static int strips_max(void)
{
	int max = strip_count * VIEW_H - VIEW_H;
#if STRIPS_HD
	/* El horneado redondea a paginas enteras y deja 375 px fuente de blanco tras el ultimo mensaje;
	 * en el original no existe (viewport con yinitial 1.0). Sin recortar el tope, "Nos vemos<333"
	 * queda 250 px (a 720p) por encima de la barra. Medido: centro en y720=330 frente a 580 en f015. */
	int pad = (375 * VIEW_H) / 1080;

	max -= pad;
	if (max < 0)
		max = 0;
#endif
	return max;
}

static int strips_begin(void)
{
	if (!strip_count)
		return 0;
	strip_pos = strips_max();
	return 1;
}

static int strips_update(void)
{
	int max = strips_max();
	int sy = input_stick_y();
	int up = input_down(BTN_UP) || sy < 0;
	int down = input_down(BTN_DOWN) || sy > 0;
	int step = input_down(BTN_R1) ? 8 : 3;
	static int hold = 0;

	if ((up && !down) || (down && !up))
		hold++;
	else
		hold = 0;
	if (hold > 12)
		step = 12;

	if (up && !down) {
		strip_pos = strip_pos - step < 0 ? 0 : strip_pos - step;
	} else if (down && !up) {
		strip_pos = strip_pos + step > max ? max : strip_pos + step;
	}

	/* Saltos de pagina con L/R (solo si no se esta desplazando arriba/abajo) */
	if (!up && !down) {
		if (input_pressed(BTN_L1))
			strip_pos = strip_pos - VIEW_H < 0 ? 0 : strip_pos - VIEW_H;
		if (input_pressed(BTN_R1))
			strip_pos = strip_pos + VIEW_H > max ? max : strip_pos + VIEW_H;
	}

	/* Tactil: arrastrar para desplazar (si el backend lo soporta) */
	{
		int tx = 0, ty = 0;
		static int last_y = -1;
		if (input_touch_down(&tx, &ty)) {
			if (last_y >= 0) {
				int dy = last_y - ty;
				if (dy > 2) {
					int d = dy > 12 ? 12 : dy;
					strip_pos = strip_pos - d < 0 ? 0 : strip_pos - d;
				} else if (dy < -2) {
					int d = -dy > 12 ? 12 : -dy;
					strip_pos = strip_pos + d > max ? max : strip_pos + d;
				}
			}
			last_y = ty;
		} else {
			last_y = -1;
		}
	}

	/* como en el original, el boton para salir esta arriba de todo: X sale al llegar al inicio del chat */
	return strip_pos == 0 && input_pressed(BTN_CROSS);
}

static void strips_draw(void)
{
	int k = strip_pos / VIEW_H, off = strip_pos % VIEW_H, i;
#if STRIPS_HD
	/* tan(12.5): el chat baja inclinado, se corre a la derecha al bajar. El -490 compensa
	 * el margen horneado en PX (lower.py) y deja la calibracion de arriba neta a cero. */
	int dx = strip_pos * 2 / 9 - (490 * VIEW_W + 960) / 1920;
#endif

	res_new_scene();
#if STRIPS_HD
	/* Fondo blanco del chat: las tiras se corren a la derecha al bajar (dx) y dejan
	 * una franja sin dibujar; sin esto se veria el negro del limpiado (T-1113). */
	video_rect(LAYER_BG, 0, VIEW_Y, SCREEN_W, VIEW_H, 255, 255, 255, 0);
	/* El original dibuja el chat y el movil encima (pantalla transparente): las tiras
	 * iguales y el arte encima recorta el sobrante. Sin movil (datos viejos), como antes. */
	{
		const Image *phone = res_get(strip_first + strip_count);

		if (phone && phone->kind <= 1)
			img_draw(phone, LAYER_SPRITE0, 0, VIEW_Y);
	}
#endif
	for (i = 0; i < 2 && k + i < strip_count; i++) {
		const Image *img = res_get(strip_first + k + i);

		if (img && img->kind <= 1)
#if STRIPS_HD
			img_draw(img, LAYER_SPRITE0, dx, VIEW_Y + i * VIEW_H - off);
#else
			img_draw(img, LAYER_SPRITE0, 0, VIEW_Y + i * VIEW_H - off);
#endif
	}
	video_clip_scene();
}

const Special special_strips = {SP_IN_GAME | SP_OWN_R1 | SP_OWN_SCENE, strips_begin, strips_update, strips_draw, 0};
