#include <string.h>
#include "app.h"
#include "input.h"
#include "special.h"
#include "text.h"
#include "video.h"

/* Puerta HD (misma condicion que VN_HD_PORT en engine/app/main.c:41, como VN_HD_TEXT en
 * engine/app/ui_text.h:5): en HD los creditos duran 78 s como el original y llevan el fondo
 * con paneo del VNB; fuera, el comportamiento de siempre (puertos terminados identicos). */
#if defined(__PSL1GHT__) || defined(__ORBIS__) || (defined(SCREEN_W) && SCREEN_W >= 1280)
#define CREDITS_HD 1
#else
#define CREDITS_HD 0
#endif

#define MAX_CREDITS 128

/* Creditos: suben solos (X los acelera, Start los termina) y al final vuelve el guion */
static int credits_count, credits_y, credits_used;
#if CREDITS_HD
static int credits_sub; /* acarreo en 1/256 px para el paso fraccionario de 78 s */
#endif
static uint8_t credits_style[MAX_CREDITS];
static uint16_t credits_off[MAX_CREDITS];
static char credits_text[4096];

void credits_clear(void)
{
	credits_count = credits_used = 0;
#if CREDITS_HD
	credits_sub = 0;
#endif
}

void credits_add(int style, const char *text, int len)
{
	if (credits_count >= MAX_CREDITS || credits_used + len + 1 > (int)sizeof(credits_text))
		return;
	credits_style[credits_count] = (uint8_t)style;
	credits_off[credits_count] = (uint16_t)credits_used;
	memcpy(credits_text + credits_used, text, len);
	credits_text[credits_used + len] = 0;
	credits_used += len + 1;
	credits_count++;
}

static int credits_begin(void)
{
	if (!credits_count)
		return 0;
	credits_y = VIEW_Y + VIEW_H;
#if CREDITS_HD
	credits_sub = 0;
#endif
	return 1;
}

static int credits_update(void)
{
	int lh = font_line_height() + VIEW_H * 4 / 180;
#if CREDITS_HD
	/* 78 s exactos como el original (panning_duration en src/credits.rpy:4): el recorrido total
	 * (vista + lineas) avanza a total*256/(78*60) por cuadro con acarreo en credits_sub. */
	int total = VIEW_H + credits_count * lh;
	int step = total * 256 / (78 * 60);

	if (input_down(BTN_CROSS))
		step += (VIEW_H * 4 / 180) * 256;
	credits_sub += step;
	credits_y -= credits_sub >> 8;
	credits_sub &= 255;
#else
	int speed = input_down(BTN_CROSS) ? VIEW_H * 4 / 180 : 1;

	credits_y -= speed;
#endif
	return credits_y + credits_count * lh < 0 || input_pressed(BTN_START);
}

static void credits_draw(void)
{
	int lh = font_line_height() + VIEW_H * 4 / 180, i;

#if !CREDITS_HD
	video_rect(LAYER_BOX, 0, 0, SCREEN_W, SCREEN_H, 0, 0, 0, 0);
#endif
	for (i = 0; i < credits_count; i++) {
		int y = credits_y + i * lh, st = credits_style[i];

		if (y < VIEW_Y - lh || y > VIEW_Y + VIEW_H)
			continue;
		draw_center(y, credits_text + credits_off[i], st == 2 ? 255 : st == 1 ? 255 : 128, st == 2 ? 220 : st == 1 ? 160 : 128,
		            st == 2 ? 40 : st == 1 ? 60 : 128);
	}
}

const Special special_credits = { SP_IN_GAME, credits_begin, credits_update, credits_draw, 0 };
