#ifndef __PSL1GHT__
#include "img.h"
#include "sdl_target.h"
#include "video.h"

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "lz4.h"

extern void sdl_draw_texture(SDL_Texture *, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int,
                             int, int, int);
extern SDL_Renderer *sdl_renderer(void);
static SDL_Texture *textures[4096];
int img_brightness = 256;
#if defined(_EE)
#define PS2_WIN_W 1024 /* textura de las panoramicas de 16 bits (draw_big_ps2) */
#define PS2_WIN_H 512
#endif

/* Sigue viva la textura que esta en ese slot? El snapshot por re-emision de video.c (T-633) guarda los dibujos del
 * cuadro anterior con su textura, y si la caché desalojo esa imagen mientras dura la transicion el puntero cuelga.
 * Slot 0 = fuera de la tabla (la fuente), que vive en video.c y no se destruye aqui. */
int texture_slot_live(int slot, SDL_Texture *t)
{
	if (slot <= 0 || slot >= (int)(sizeof(textures) / sizeof(textures[0])))
		return t != 0;
	return textures[slot] == t;
}

/* Como esta empaquetado el pixel segun el perfil de la consola (docs/formato-img.md): los bits 3-4 de flags dicen el
 * formato cuando no hay paleta de 256 (`ncolors` = 0). En PSP el fondo va en 565 y el sprite en 4444 porque 565 no
 * tiene alfa; en las consolas con VRAM de sobra todo va en 32 bits. */
#define FMT_SHIFT 3
#define FMT_MASK  3
#define FMT_PAL   0
#define FMT_565   1
#define FMT_4444  2
#define FMT_8888  3
#if defined(VN_PSP_NATIVE_MENU)
/* El renderer GE puede reorganizar una textura despues del primer dibujo. Los fondos grandes que se actualizan
 * mientras corre una panoramica deben dividirse en texturas estaticas, igual que los sprites grandes. */
#define IMG_TILE_LARGE_OPAQUE 1
#else
#define IMG_TILE_LARGE_OPAQUE 0
#endif
#define PAL_TAIL    (24 + 512) /* donde estan las dos u32 de tamano cuando la paleta va detras del header */
#define NO_PAL_TAIL 24         /* y donde estan cuando no hay paleta */

static unsigned rd16(const uint8_t *p)
{
	return p[0] | ((unsigned)p[1] << 8);
}
static unsigned rd32(const uint8_t *p)
{
	return p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static int img_fmt(const uint8_t *f)
{
	return (f[5] >> FMT_SHIFT) & FMT_MASK;
}
static int img_tail(const uint8_t *f)
{
	return rd16(f + 22) ? PAL_TAIL : NO_PAL_TAIL;
}

/* Paleta IMG1: 256 palabras RGB555 en f+24. El indice 0 es transparente si flags trae el bit 1 y un color con el
 * bit 0x8000 se dibuja al 50 % cuando IMG_TRANSLUCENT esta activo. */
static uint32_t pal_pixel(const uint8_t *pal, unsigned ix, uint8_t flags)
{
	unsigned c = rd16(pal + ix * 2);
	unsigned r = (c & 31) * 255 / 31, g = ((c >> 5) & 31) * 255 / 31, b = ((c >> 10) & 31) * 255 / 31;
#if defined(_EE)
	unsigned a = (ix == 0 && (flags & 1)) ? 0 : 128;
	if ((flags & IMG_TRANSLUCENT) && (c & 0x8000))
		a = 64;
#else
	unsigned a = (ix == 0 && (flags & 1)) ? 0 : 255;
	if ((flags & IMG_TRANSLUCENT) && (c & 0x8000))
		a = 128;
#endif
	return (a << 24) | (b << 16) | (g << 8) | r;
}

/* Tabla de 256 entradas por imagen: expandir la paleta con las tres divisiones de pal_pixel costaba decenas de
 * milisegundos por carga en PSP (57 600 pixeles en cada subida de la ventana grande tambien), y en un MIPS sin
 * divisor es lo unico que se paga por pixel. */
static void pal_lut(const uint8_t *pal, uint8_t flags, uint32_t *lut)
{
	int i;

	for (i = 0; i < 256; i++)
		lut[i] = pal_pixel(pal, i, flags);
}

/* Pixel de un perfil en color verdadero expandido a RGBA32, para la ventana de las panoramicas. Multiplicar por 8
 * y sumar los bits altos: es lo mismo que *255/31 y *255/15 sin divisor (D28). */
static uint32_t true_pixel(const uint8_t *p, int fmt)
{
	unsigned c, r, g, b, a = 255;

	if (fmt == FMT_8888)
		return rd32(p); /* ya viene en R,G,B,A = SDL_PIXELFORMAT_RGBA32 */
	c = rd16(p);
	if (fmt == FMT_4444) {
		r = ((c >> 12) & 15) * 17;
		g = ((c >> 8) & 15) * 17;
		b = ((c >> 4) & 15) * 17;
		a = (c & 15) * 17;
	} else {
		r = ((c >> 11) & 31) * 8 + 4;
		g = ((c >> 5) & 63) * 4 + 2;
		b = (c & 31) * 8 + 4;
	}
	return (a << 24) | (b << 16) | (g << 8) | r;
}

/* En CT32 del GS el canal alpha va de 0 a 128 (no 0 a 255 como SDL). */
static uint32_t upload_pixel(const uint8_t *p, int fmt)
{
	uint32_t pixel = true_pixel(p, fmt);
#if defined(_EE)
	if (fmt == FMT_4444 || fmt == FMT_8888) {
		unsigned a = pixel >> 24;
		pixel = (pixel & 0x00ffffffu) | (((a * 128 + 127) / 255) << 24);
	}
#endif
	return pixel;
}

static int read_header(Image *img, const uint8_t *f, int n)
{
	int tail;

	img->loaded = 0;
	img->big = 0;
	if (n < 24 || memcmp(f, "IMG1", 4))
		return -1;
	/* Con perfil en color verdadero no va paleta: `ncolors` vale 0 y el bloque de 512 bytes desaparece. */
	tail = rd16(f + 22) ? PAL_TAIL : NO_PAL_TAIL;
	if (n < tail + 8)
		return -1;
	img->kind = f[4];
	img->flags = f[5];
	img->full_w = rd16(f + 6);
	img->full_h = rd16(f + 8);
	img->x = rd16(f + 10);
	img->y = rd16(f + 12);
	img->w = rd16(f + 14);
	img->h = rd16(f + 16);
	memcpy(img->solid, f + 18, 4);
	return 0;
}

/* Lado mas largo de la textura que admite el renderer; 0 = sin limite (software y dummy no lo reportan).
 * VN_MAX_TEX lo fija en las pruebas de PC para dibujar una consola chica sin encender su emulador. */
static int max_texture_dim(void)
{
	static int cached = -1;
	const char *env = getenv("VN_MAX_TEX");
	SDL_RendererInfo info;
	int w, h;

	if (cached > 0)
		return cached;
	if (env && *env) {
		cached = atoi(env);
		return cached;
	}
#ifdef VN_PSP_NATIVE_MENU
	/* También en el banco de pruebas: ejercitar el mismo camino de panorámicas que PSP. */
	return 512;
#endif
	if (!sdl_renderer() || SDL_GetRendererInfo(sdl_renderer(), &info) != 0)
		return 0;
	w = info.max_texture_width;
	h = info.max_texture_height;
	if (w <= 0 || h <= 0)
		return 0;
	cached = w < h ? w : h;
	return cached;
}

/* Cota conservadora de memoria de una entrada PSP: SDL redondea a potencias de
 * dos y puede convertir el formato. Cuenta 4 B/texel hasta medir el driver fijado.
 * Cada imagen grande guarda su bitmap y una ventana de textura independiente. */
uint32_t img_memory_bound(const uint8_t *file, int size)
{
	Image image = {0};
	unsigned w = 2, h = 2, bpp;
	if (read_header(&image, file, size) != 0)
		return 0;
	if (image.kind > 1 || !image.w || !image.h)
		return 0;
#if defined(_EE)
	{
		/* gsKit guarda la textura con su tamano real: 2 B/texel en 565 (CT16) y 4 en el resto (CT32). */
		unsigned texel = img_fmt(file) == FMT_565 ? 2 : 4;
		if (image.w > 1024 || image.h > 1024)
			return image.kind == 1 ? (uint32_t)image.w * image.h * 4
			                       : rd32(file + img_tail(file)) + (texel == 2 ? PS2_WIN_W * PS2_WIN_H * 2
			                                                                   : BIG_WIN_W * BIG_WIN_H * 4);
		return (uint32_t)image.w * image.h * texel;
	}
#endif
	if (image.w > 512 || image.h > 512) {
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
		/* Igual que img_load_big: en HD los FMT_8888 van en mosaicos, no en bitmap mas ventana. */
		if (image.kind == 1 || IMG_TILE_LARGE_OPAQUE || img_fmt(file) == FMT_8888) {
#else
		if (image.kind == 1 || IMG_TILE_LARGE_OPAQUE) {
#endif
			/* Transparencias grandes se parten en texturas <=512, sin cargar una copia RGBA entera. */
			unsigned x, y, total = 0,
			               tile_bpp = img_fmt(file) == FMT_PAL || img_fmt(file) == FMT_8888 ? 4 : 2;
			for (y = 0; y < image.h; y += 512)
				for (x = 0; x < image.w; x += 512) {
					unsigned tw = image.w - x < 512 ? image.w - x : 512;
					unsigned th = image.h - y < 512 ? image.h - y : 512;
					unsigned pw = 2, ph = 2;
					while (pw < tw)
						pw <<= 1;
					while (ph < th)
						ph <<= 1;
					total += pw * ph * tile_bpp;
				}
			return total;
		}
		while (w < BIG_WIN_W)
			w <<= 1;
		while (h < BIG_WIN_H)
			h <<= 1;
		bpp = 4;
#if defined(VN_PSP_NATIVE_MENU)
		if (img_fmt(file) == FMT_565)
			bpp = 2;
#endif
		return rd32(file + img_tail(file)) + w * h * bpp;
	}
	bpp = 4;
	if (image.w <= 512 && image.h <= 512) {
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
		/* En HD cada formato va a sus bits de verdad (img_upload_true solo deja 16 bits a 565/4444);
		 * fuera de HD los assets de PSP son de 16 bits. */
		if (img_fmt(file) == FMT_565 || img_fmt(file) == FMT_4444)
			bpp = 2;
#else
		/* Native PSP assets are 16-bit; SDL may wrap them in a 32-bit host texture. */
		bpp = 2;
#endif
	}
	while (w < image.w)
		w <<= 1;
	while (h < image.h)
		h <<= 1;
	return w * h * bpp;
}

/* ---------------------------------------------------------------- imagenes grandes (img_load_big)
 * En PSP y con transparencia, los bitmaps se dividen en texturas <=512. En los otros perfiles el bitmap completo
 * queda en RAM y se actualiza solo la ventana visible. Son los fondos que se recorren con Pan (stairs 1328x383 y
 * fanglookback 320x746), que no caben enteros en una textura PSP. Cada imagen mantiene su propio registro: el guion
 * precarga dos fondos grandes a la vez (ruta-1 carga stairs y fanglookback juntos). */
#define BIG_BYTES (4 * 1024 * 1024) /* en 16 bits, la panoramica de PSP (1992x574) ocupa 2,3 MB */
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
/* Puertos HD: las panoramicas van en mosaicos de 512 (I0004 del perfil ps4: 7968x2296 RGBA = 73 MB). */
#define BIG_RAW_MAX (128u * 1024u * 1024u)
#else
#define BIG_RAW_MAX BIG_BYTES
#endif
#define BIG_RECS 4                 /* registros simultaneos: acota la RAM que pueden ocupar las grandes */
#define BIG_SLOT (4096 - BIG_RECS) /* registro por imagen grande; img_load no reparte estas ranuras */

typedef struct {
	const Image *owner; /* Image del cache dueña de estos datos; 0 = hueco libre */
	uint8_t *idx;       /* todo el bitmap: indices (fmt = FMT_PAL) o pixeles del perfil */
	uint8_t fmt;
	uint32_t lut[256]; /* paleta expandida una vez: la PSP no tiene divisor y se paga por pixel */
	SDL_Texture *window;
	Uint32 window_format;
	int window_bpp;
	int win_x, win_y, win_w, win_h;
	int view_x, view_y; /* PS2: vista del cuadro anterior, para saber hacia donde avanza el Pan */
	Image *tiles;
	int tile_count;
} BigRec;

static BigRec bigs[BIG_RECS];
static union {
	uint32_t rgba32[BIG_WIN_W * BIG_WIN_H];
	uint16_t native16[BIG_WIN_W * BIG_WIN_H];
} big_win;

static BigRec *big_of(const Image *img)
{
	int i;

	for (i = 0; i < BIG_RECS; i++)
		if (bigs[i].owner == img)
			return &bigs[i];
	return 0;
}

static BigRec *big_free_slot(void)
{
	int i;

	for (i = 0; i < BIG_RECS; i++)
		if (!bigs[i].owner)
			return &bigs[i];
	return 0;
}

static void big_drop(BigRec *rec)
{
	if (rec->window) {
#ifdef VN_PSP_TEXTURE_DIAG
		printf("img: destroy big-window rec=%d ptr=%p\n", (int)(rec - bigs), (void *)rec->window);
#endif
		SDL_DestroyTexture(rec->window);
		textures[BIG_SLOT + (rec - bigs)] = NULL;
	}
	free(rec->idx);
	if (rec->tiles) {
		int i;
		for (i = 0; i < rec->tile_count; i++) {
			int slot = rec->tiles[i].vram_x;
			if (slot > 0 && slot < BIG_SLOT && textures[slot]) {
#ifdef VN_PSP_TEXTURE_DIAG
				printf("img: destroy big-tile rec=%d tile=%d slot=%d ptr=%p\n", (int)(rec - bigs), i,
				       slot, (void *)textures[slot]);
#endif
				SDL_DestroyTexture(textures[slot]);
				textures[slot] = NULL;
			}
		}
		free(rec->tiles);
	}
	memset(rec, 0, sizeof(*rec));
}

/* Suelta lo que la entrada tuviera subido antes de cargar otra imagen en ella. Sin esto el registro de la ventana
 * quedaria apuntando a una ranura de la cache que ya es de otra imagen, y el descompresor escribiria
 * img->w*img->h bytes en el buffer de la anterior (acceso fuera de memoria que PPSSPP reporta en ruta-1). */
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
void img_async_discard(const Image *img);
static int texture_slot(SDL_Texture *t);
static int img_upload_true(Image *img, uint8_t *px, int fmt);
static SDL_TextureAccess true_texture_access(int w, int h, int bpp);
#endif
static void img_forget(Image *img)
{
	BigRec *rec = big_of(img);
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* Cancela antes de soltar: si no, el bombeo escribiria en un registro ya de otra imagen. */
	img_async_discard(img);
	rec = big_of(img);
#endif
#ifdef VN_TRACE
	if (img->vram_x)
		printf("img: forget slot=%u big=%u loaded=%u owner=%u\n", (unsigned)img->vram_x, (unsigned)img->big,
		       (unsigned)img->loaded, rec != NULL);
#endif

	if (rec)
		big_drop(rec);
	if (img->vram_x > 0 && img->vram_x < BIG_SLOT && textures[img->vram_x]) {
#ifdef VN_PSP_TEXTURE_DIAG
		printf("img: destroy slot=%u ptr=%p big=%u loaded=%u owner=%u\n", (unsigned)img->vram_x,
		       (void *)textures[img->vram_x], (unsigned)img->big, (unsigned)img->loaded, rec != NULL);
#endif
		SDL_DestroyTexture(textures[img->vram_x]);
		textures[img->vram_x] = NULL;
	}
	img->vram_x = 0;
	img->big = 0;
}

#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
/* ---------------------------------------- panoramicas por bandas (T-971/T-1003)
 * Las panoramicas (>16 MiB) se decodifican (LZ4) y se suben por bandas en el hilo principal, repartido en
 * <=8 ms por cuadro (bombeo en res_tick). Sin hilo worker ni bitmap completo retenido (T-1003): el pico era
 * crudo+textura+residente porque el hilo retenia todo el crudo (hasta 73 MiB) mientras se subia. La banda
 * retenida son 4 MiB como mucho. Si al dibujar aun no esta lista, se termina de forma sincrona. */
#define SJOB_SLOTS     4
#define SJOB_FRAME_MS  8
#define SJOB_FINISH_MS 2000
/* Tope de bytes comprimidos en cola (T-1003): unas 4 panoramicas medias; por encima se difiere al
 * proximo prefetch en vez de retener mas. */
#define SJOB_QUEUE_MAX (32u * 1024u * 1024u)
/* Banda decodificada retenida (T-1003): la subida consume por bandas y se reutiliza el buffer. */
#define SJOB_BAND_MAX (4u * 1024u * 1024u)
/* Ventana de historia para las coincidencias LZ4 (el desplazamiento cabe en 16 bits). */
#define SJOB_HIST (64u * 1024u)
typedef enum { SJOB_FREE, SJOB_QUEUED, SJOB_ACTIVE, SJOB_FAILED } SJobState;
typedef struct {
	SJobState state;
	unsigned seq;
	const Image *owner;
	uint8_t *file; /* Fichero IMG1 completo, propiedad del trabajo; se libera al terminar. */
	int file_size;
	int comp_size;
	uint32_t raw;
	int fmt, w, h, bpp, kind;
	uint16_t ix, iy, iw, ih, full_w, full_h;
	uint8_t flags;
	uint32_t bound;
	int tiled; /* 1 mosaicos, 0 textura unica, -1 ventana (el bitmap se adopta) */
	BigRec *rec;
	SDL_Texture *tex;
	int tex_slot;
	int rows_done;
	int band_rows;
	uint8_t *band; /* bytes finales de subida de la banda en curso */
	uint8_t *idx;  /* indices PAL de la banda en curso (solo formato paleta) */
	uint8_t *hist; /* ultimos 64 KiB decodificados, para las coincidencias */
	int tile_fmt, tile_bpp, count;
	uint32_t lut[256];
	/* LZ4 reanudable: la entrada esta entera en RAM; solo la salida va por bandas. */
	const uint8_t *ip, *iend;
	int phase, left;
	unsigned off, m;
	uint32_t out_done;
} SJob;

static SJob sjobs[SJOB_SLOTS];
static unsigned sjob_seq;

enum { SP_TOKEN, SP_LIT, SP_MATCH };

/* Un paso LZ4 hacia `dst` (hasta `space` bytes). 1 = bloque completo, 0 = pide mas salida, -1 = error. */
static int sjob_lz(SJob *job, uint8_t *dst, uint32_t space)
{
	uint8_t *op = dst;
	uint32_t left = space;

	if (job->out_done == job->raw)
		return 1;
	while (left > 0 && job->out_done < job->raw) {
		if (job->phase == SP_TOKEN) {
			unsigned token, lit;
			if (job->ip >= job->iend)
				return -1;
			token = *job->ip++;
			lit = token >> 4;
			if (lit == 15) {
				unsigned b;
				lit = 15;
				do {
					if (job->ip >= job->iend)
						return -1;
					b = *job->ip++;
					lit += b;
				} while (b == 255);
			}
			job->left = (int)lit;
			job->m = token & 15u;
			job->phase = SP_LIT;
		}
		if (job->phase == SP_LIT) {
			uint32_t n = (uint32_t)job->left < left ? (uint32_t)job->left : left;
			uint32_t k;
			if (job->ip + n > job->iend)
				return -1;
			for (k = 0; k < n; k++) {
				uint8_t b = *job->ip++;
				*op++ = b;
				job->hist[job->out_done & (SJOB_HIST - 1)] = b;
				job->out_done++;
			}
			left -= n;
			job->left -= (int)n;
			if (job->left > 0)
				return 0;
			if (job->ip >= job->iend)
				return job->out_done == job->raw ? 1 : -1;
			if (job->ip + 2 > job->iend)
				return -1;
			job->off = (unsigned)job->ip[0] | ((unsigned)job->ip[1] << 8);
			job->ip += 2;
			if (job->off == 0 || job->off > job->out_done)
				return -1;
			if (job->m == 15) {
				unsigned b, match = 15;
				do {
					if (job->ip >= job->iend)
						return -1;
					b = *job->ip++;
					match += b;
				} while (b == 255);
				job->left = (int)(match + 4);
			} else {
				job->left = (int)job->m + 4;
			}
			job->phase = SP_MATCH;
		}
		if (job->phase == SP_MATCH) {
			uint32_t n = (uint32_t)job->left < left ? (uint32_t)job->left : left;
			uint32_t k;
			for (k = 0; k < n; k++) {
				uint8_t b = job->hist[(job->out_done - job->off) & (SJOB_HIST - 1)];
				*op++ = b;
				job->hist[job->out_done & (SJOB_HIST - 1)] = b;
				job->out_done++;
			}
			left -= n;
			job->left -= (int)n;
			if (job->left > 0)
				return 0;
			job->phase = SP_TOKEN;
		}
	}
	return job->out_done == job->raw ? 1 : 0;
}

static SJob *sjob_of(const Image *img)
{
	int i;

	for (i = 0; i < SJOB_SLOTS; i++)
		if (sjobs[i].owner == img && sjobs[i].state != SJOB_FREE)
			return &sjobs[i];
	return 0;
}

/* Suelta lo parcial de un trabajo sin tocar texturas ajenas. */
static void sjob_free(SJob *job)
{
	if (job->tex) {
		if (job->tex_slot > 0 && job->tex_slot < BIG_SLOT && textures[job->tex_slot] == job->tex)
			textures[job->tex_slot] = NULL;
		SDL_DestroyTexture(job->tex);
		job->tex = NULL;
	}
	if (job->rec) {
		big_drop(job->rec);
		job->rec = NULL;
	}
	free(job->hist);
	job->hist = NULL;
	free(job->band);
	job->band = NULL;
	free(job->idx);
	job->idx = NULL;
	free(job->file);
	job->file = NULL;
}

/* Crea la textura (o mosaico) y la banda; reserva el BigRec o la ventana. 0 ok, -1 abortar. */
static int sjob_activate(SJob *job, const Image *img)
{
	int out_bpp;
	int rows;
	size_t need;
	Image *dst = (Image *)img;
	dst->x = job->ix;
	dst->y = job->iy;
	dst->w = job->iw;
	dst->h = job->ih;
	dst->flags = job->flags;
	dst->full_w = job->full_w;
	dst->full_h = job->full_h;
	(void)img;
	job->hist = malloc(SJOB_HIST);
	if (!job->hist)
		return -1;
	if (job->tiled < 0) {
		BigRec *rec = big_free_slot();
		if (!rec)
			return -1;
		memset(rec, 0, sizeof(*rec));
		rec->owner = job->owner;
		rec->idx = malloc(job->raw ? job->raw : 1);
		if (!rec->idx) {
			memset(rec, 0, sizeof(*rec));
			return -1;
		}
		rec->fmt = (uint8_t)job->fmt;
		if (job->fmt == FMT_PAL)
			memcpy(rec->lut, job->lut, sizeof(rec->lut));
		job->rec = rec;
		job->band_rows = job->h < 256 ? job->h : 256;
		job->ip = job->file + img_tail(job->file) + 8;
		job->iend = job->ip + (size_t)job->comp_size;
		job->phase = SP_TOKEN;
		return 0;
	}
	if (job->tiled) {
		BigRec *rec = big_free_slot();
		int i, tw, th;
		if (!rec)
			return -1;
		memset(rec, 0, sizeof(*rec));
		rec->owner = job->owner;
		job->rec = rec;
		rec->tiles = calloc((size_t)job->count, sizeof(*rec->tiles));
		if (!rec->tiles)
			return -1;
		rec->tile_count = job->count;
		for (i = 0; i < job->count; i++) {
			Uint32 sf = job->tile_fmt == FMT_565    ? SDL_PIXELFORMAT_RGB565
			            : job->tile_fmt == FMT_4444 ? SDL_PIXELFORMAT_RGBA4444
			                                        : SDL_PIXELFORMAT_RGBA32;
			int cols = (job->w + 511) / 512;
			int tx = (i % cols) * 512, ty = (i / cols) * 512;
			SDL_Texture *t;
			int slot;
			tw = job->w - tx < 512 ? job->w - tx : 512;
			th = job->h - ty < 512 ? job->h - ty : 512;
			if (!sdl_renderer())
				return -1;
			t = SDL_CreateTexture(sdl_renderer(), sf, SDL_TEXTUREACCESS_STATIC, tw, th);
			if (!t)
				return -1;
			slot = texture_slot(t);
			if (slot < 0) {
				SDL_DestroyTexture(t);
				return -1;
			}
			rec->tiles[i] = *(Image *)job->owner;
			rec->tiles[i].x = (uint16_t)(job->ix + tx);
			rec->tiles[i].y = (uint16_t)(job->iy + ty);
			rec->tiles[i].w = (uint16_t)tw;
			rec->tiles[i].h = (uint16_t)th;
			rec->tiles[i].loaded = rec->tiles[i].big = 0;
			rec->tiles[i].vram_x = (uint16_t)slot;
		}
	} else {
		Uint32 sf = job->fmt == FMT_565    ? SDL_PIXELFORMAT_RGB565
		            : job->fmt == FMT_4444 ? SDL_PIXELFORMAT_RGBA4444
		                                   : SDL_PIXELFORMAT_RGBA32;
		SDL_Texture *t;
		int slot, ubpp = job->bpp == 1 ? 4 : job->bpp;
		if (!sdl_renderer())
			return -1;
		t = SDL_CreateTexture(sdl_renderer(), sf, true_texture_access(job->w, job->h, ubpp), job->w, job->h);
		if (!t)
			return -1;
		slot = texture_slot(t);
		if (slot < 0) {
			SDL_DestroyTexture(t);
			return -1;
		}
		job->tex = t;
		job->tex_slot = slot;
	}
	out_bpp = job->tiled ? job->tile_bpp : (job->fmt == FMT_PAL ? 4 : job->bpp);
	rows = (int)(SJOB_BAND_MAX / ((size_t)job->w * (size_t)out_bpp));
	if (rows < 1)
		rows = 1;
	if (rows > job->h)
		rows = job->h;
	job->band_rows = rows;
	need = (size_t)rows * (size_t)job->w * (size_t)out_bpp;
	job->band = malloc(need ? need : 1);
	if (!job->band)
		return -1;
	if (job->fmt == FMT_PAL) {
		job->idx = malloc((size_t)rows * (size_t)job->w);
		if (!job->idx)
			return -1;
	}
	job->ip = job->file + img_tail(job->file) + 8;
	job->iend = job->ip + (size_t)job->comp_size;
	job->phase = SP_TOKEN;
	return 0;
}

/* Decodifica y sube una banda (filas rows_done..); la ventana solo decodifica. 1 = termino, 0 = queda, -1 = fallo. */
static int sjob_band(SJob *job, const Image *img)
{
	int rows = job->h - job->rows_done;
	int out_bpp = job->tiled ? job->tile_bpp : (job->fmt == FMT_PAL ? 4 : job->bpp);
	int r, want, x;
	uint8_t *dst;
	(void)img;
	if (rows > job->band_rows)
		rows = job->band_rows;
	if (rows <= 0)
		return -1;
	if (job->tiled < 0)
		dst = job->rec->idx + (size_t)job->rows_done * (size_t)job->w * (size_t)job->bpp;
	else if (job->fmt == FMT_PAL)
		dst = job->idx;
	else
		dst = job->band;
	want = rows * job->w * (job->fmt == FMT_PAL && job->tiled >= 0 ? 1 : job->bpp);
	{
		int rc = sjob_lz(job, dst, (uint32_t)want);
		if (rc < 0)
			return -1;
		if (job->fmt == FMT_PAL && job->tiled >= 0) {
			uint8_t *row = job->band;
			for (r = 0; r < rows; r++) {
				const uint8_t *srcrow = job->idx + (size_t)r * (size_t)job->w;
				uint32_t *dstrow = (uint32_t *)(row + (size_t)r * (size_t)job->w * 4);
				for (x = 0; x < job->w; x++)
					dstrow[x] = job->lut[srcrow[x]];
			}
		}
		if (rc > 0 && (uint32_t)(job->rows_done + rows) * (uint32_t)job->w *
		                      (uint32_t)(job->fmt == FMT_PAL ? 1 : job->bpp) !=
		                  job->raw)
			return -1;
	}
	if (job->tiled < 0) {
		job->rows_done += rows;
		return job->rows_done >= job->h ? 1 : 0;
	}
	if (job->tiled) {
		int cols = (job->w + 511) / 512;
		int i;
		for (i = 0; i < job->count; i++) {
			int tx = (i % cols) * 512, ty = (i / cols) * 512;
			int tw = job->w - tx < 512 ? job->w - tx : 512;
			int th = job->h - ty < 512 ? job->h - ty : 512;
			int y0 = job->rows_done > ty ? job->rows_done - ty : 0;
			int y1 = job->rows_done + rows < ty + th ? job->rows_done + rows - ty : th;
			if (y1 > y0) {
				SDL_Rect area;
				const uint8_t *src =
				    job->band + ((size_t)(ty + y0 - job->rows_done) * (size_t)job->w + (size_t)tx) *
				                    (size_t)job->tile_bpp;
				area.x = 0;
				area.y = y0;
				area.w = tw;
				area.h = y1 - y0;
				if (SDL_UpdateTexture(textures[job->rec->tiles[i].vram_x], &area, src,
				                      job->w * job->tile_bpp) != 0)
					return -1;
			}
		}
	} else {
		SDL_Rect area;
		area.x = 0;
		area.y = job->rows_done;
		area.w = job->w;
		area.h = rows;
		if (SDL_UpdateTexture(job->tex, &area, job->band, job->w * out_bpp) != 0)
			return -1;
	}
	job->rows_done += rows;
	return job->rows_done >= job->h ? 1 : 0;
}

static void sjob_discard(SJob *job)
{
	sjob_free(job);
	memset(job, 0, sizeof(*job));
}

int img_async_queue(const Image *owner, uint8_t *file, int n)
{
	Image tmp = {0};
	int i, slot = -1, tail, fmt, bpp, max, big, comp;
	uint32_t raw, queued = 0;
	if (read_header(&tmp, file, n) != 0 || tmp.kind > 1 || !tmp.w || !tmp.h)
		return -1;
	tail = img_tail(file);
	fmt = img_fmt(file);
	bpp = fmt == FMT_PAL ? 1 : fmt == FMT_8888 ? 4 : 2;
	raw = rd32(file + tail);
	comp = (int)rd32(file + tail + 4);
	if (raw != (uint32_t)tmp.w * tmp.h * bpp || comp <= 0 || tail + 8 + comp > n)
		return -1;
	max = max_texture_dim();
	big = max > 0 && (tmp.w > max || tmp.h > max);
	for (i = 0; i < SJOB_SLOTS; i++) {
		if (sjobs[i].state == SJOB_FREE && slot < 0)
			slot = i;
		else if (sjobs[i].state != SJOB_FREE)
			queued += (uint32_t)sjobs[i].comp_size;
	}
	if (slot < 0 || queued + (uint32_t)comp > SJOB_QUEUE_MAX)
		return -1;
	memset(&sjobs[slot], 0, sizeof(sjobs[slot]));
	sjobs[slot].state = SJOB_QUEUED;
	sjobs[slot].seq = sjob_seq++;
	sjobs[slot].owner = owner;
	sjobs[slot].file = file;
	sjobs[slot].file_size = n;
	sjobs[slot].comp_size = comp;
	sjobs[slot].raw = raw;
	sjobs[slot].fmt = fmt;
	sjobs[slot].w = tmp.w;
	sjobs[slot].h = tmp.h;
	sjobs[slot].ix = tmp.x;
	sjobs[slot].iy = tmp.y;
	sjobs[slot].iw = tmp.w;
	sjobs[slot].ih = tmp.h;
	sjobs[slot].full_w = tmp.full_w;
	sjobs[slot].full_h = tmp.full_h;
	sjobs[slot].flags = tmp.flags;
	sjobs[slot].bpp = bpp;
	sjobs[slot].kind = tmp.kind;
	sjobs[slot].bound = img_memory_bound(file, n);
	if (!big)
		sjobs[slot].tiled = 0;
	else if (tmp.kind == 1 || IMG_TILE_LARGE_OPAQUE || fmt == FMT_8888)
		sjobs[slot].tiled = 1;
	else
		sjobs[slot].tiled = -1;
	sjobs[slot].tile_fmt = fmt == FMT_PAL ? FMT_8888 : fmt;
	sjobs[slot].tile_bpp = fmt == FMT_PAL ? 4 : bpp;
	sjobs[slot].count = (tmp.w + 511) / 512 * ((tmp.h + 511) / 512);
	if (fmt == FMT_PAL)
		pal_lut(file + 24, tmp.flags, sjobs[slot].lut);
	return 0;
}

int img_async_pending(const Image *img)
{
	SJob *job = sjob_of(img);

	return job != 0 && job->state != SJOB_FREE;
}

uint32_t img_async_bound(const Image *img)
{
	SJob *job = sjob_of(img);

	return job && job->state != SJOB_FREE ? job->bound : 0;
}

int img_async_pending_any(void)
{
	int i;

	for (i = 0; i < SJOB_SLOTS; i++)
		if (sjobs[i].state == SJOB_QUEUED || sjobs[i].state == SJOB_ACTIVE)
			return 1;
	return 0;
}

/* Avanza el trabajo mas antiguo hasta agotar 8 ms. Devuelve el owner si completo uno (con su cota), o 0. */
const Image *img_async_pump(uint32_t *bound)
{
	Uint32 start = SDL_GetTicks();
	int i, slot = -1;

	for (i = 0; i < SJOB_SLOTS; i++)
		if ((sjobs[i].state == SJOB_QUEUED || sjobs[i].state == SJOB_ACTIVE) &&
		    (slot < 0 || sjobs[i].seq < sjobs[slot].seq))
			slot = i;
	if (slot < 0)
		return 0;
	for (;;) {
		SJob *job = &sjobs[slot];
		const Image *owner = job->owner;
		int step;
		if (job->state == SJOB_QUEUED) {
			if (sjob_activate(job, owner) != 0) {
				sjob_discard(job);
				return 0;
			}
			job->state = SJOB_ACTIVE;
		}
		step = sjob_band(job, owner);
		if (step < 0) {
			sjob_discard(job);
			return 0;
		}
		if (step > 0) {
			Image *img = (Image *)owner;
			if (job->tiled) {
				int k;
				img->vram_x = (uint16_t)(BIG_SLOT + (job->rec - bigs));
				for (k = 0; k < job->count; k++)
					job->rec->tiles[k].loaded = 1;
			} else {
				img->vram_x = (uint16_t)job->tex_slot;
			}
			img->big = job->tiled ? 1 : 0;
			img->loaded = 1;
			free(job->band);
			job->band = NULL;
			free(job->idx);
			job->idx = NULL;
			free(job->hist);
			job->hist = NULL;
			free(job->file);
			job->file = NULL;
			if (bound)
				*bound = job->bound;
			memset(job, 0, sizeof(*job));
			return owner;
		}
		if ((Uint32)(SDL_GetTicks() - start) >= SJOB_FRAME_MS)
			return 0;
	}
}

/* Termina ya un trabajo pendiente (fallback de dibujo). 1 completo (cota fuera), -1 fallo. */
int img_async_finish(const Image *img, uint32_t *bound)
{
	Uint32 start = SDL_GetTicks();
	for (;;) {
		SJob *job = sjob_of(img);
		uint32_t b = 0;
		const Image *owner;
		if (!job || job->state == SJOB_FAILED)
			return -1;
		owner = img_async_pump(&b);
		if (owner == img) {
			if (bound)
				*bound = b;
			return 1;
		}
		if ((Uint32)(SDL_GetTicks() - start) > SJOB_FINISH_MS)
			return -1;
		SDL_Delay(1);
	}
}

void img_async_discard(const Image *img)
{
	int i;

	for (i = 0; i < SJOB_SLOTS; i++)
		if (sjobs[i].owner == img && sjobs[i].state != SJOB_FREE)
			sjob_discard(&sjobs[i]);
}
#endif

static SDL_Texture *win_texture(BigRec *rec)
{
	if (!rec->window && sdl_renderer()) {
		/* PSP swizzles static textures on first draw; later linear updates corrupt them. */
		rec->window_format = SDL_PIXELFORMAT_RGBA32;
		rec->window_bpp = 4;
#if defined(VN_PSP_NATIVE_MENU)
		if (rec->fmt == FMT_565) {
			/* El renderer PSP solo reconoce BGR565; RGB565 usa la ruta RGBA8888
			 * aunque el buffer siga siendo de 16 bits. */
			rec->window_format = SDL_PIXELFORMAT_BGR565;
			rec->window_bpp = 2;
		}
#elif defined(_EE)
		if (rec->fmt == FMT_565) {
			/* CT16 del GS, como el resto de imagenes 565 del perfil: la mitad que subir por cuadro. */
			rec->window_format = SDL_PIXELFORMAT_ABGR1555;
			rec->window_bpp = 2;
		}
#endif
		rec->window = SDL_CreateTexture(sdl_renderer(), rec->window_format, SDL_TEXTUREACCESS_STREAMING,
#if defined(_EE)
		                                rec->window_bpp == 2 ? PS2_WIN_W : BIG_WIN_W,
		                                rec->window_bpp == 2 ? PS2_WIN_H : BIG_WIN_H);
#else
		                                BIG_WIN_W, BIG_WIN_H);
#endif
		if (rec->window)
			textures[BIG_SLOT + (rec - bigs)] = rec->window;
	}
	return rec->window;
}

/* Perfil en color verdadero: el bitmap ya son pixeles. Se sube en el formato nativo de la GPU (mitad de VRAM en las
 * consolas de 16 bits); si el driver de la consola no lo acepta, se expande a RGBA32 y se prueba con eso. */
static int texture_slot(SDL_Texture *t)
{
	int slot;

	for (slot = 1; slot < BIG_SLOT && textures[slot]; slot++)
		;
	if (slot >= BIG_SLOT)
		return -1;
	textures[slot] = t;
	return slot;
}

/* SDL's PSP renderer swizzles static textures in 8-row blocks and 16-byte
 * columns. Textures padded below either minimum can overrun its allocation
 * (for example pocky: 41x2 RGBA4444); streaming textures skip that swizzler. */
static SDL_TextureAccess true_texture_access(int w, int h, int bpp)
{
#if defined(__PSP__)
	int tw = 2, th = 2;
	while (tw < w)
		tw <<= 1;
	while (th < h)
		th <<= 1;
	if (tw * bpp < 16 || th < 8)
		return SDL_TEXTUREACCESS_STREAMING;
#else
	(void)w;
	(void)h;
	(void)bpp;
#endif
	return SDL_TEXTUREACCESS_STATIC;
}

static int img_upload_true(Image *img, uint8_t *px, int fmt);

static int img_load_true(Image *img, const uint8_t *src, int comp, uint32_t raw, int fmt)
{
	int bpp = fmt == FMT_8888 ? 4 : 2;
	uint8_t *px;
#if defined(__ORBIS__) && defined(VN_TRACE)
	if (raw != (uint32_t)img->w * img->h * bpp) {
		printf("img: decode-fail why=raw raw=%lu esperado=%lu w=%u h=%u bpp=%d\n", (unsigned long)raw,
		       (unsigned long)img->w * img->h * bpp, (unsigned)img->w, (unsigned)img->h, bpp);
		return -1;
	}
#else
	if (raw != (uint32_t)img->w * img->h * bpp)
		return -1;
#endif
	px = malloc(raw);
#if defined(__ORBIS__) && defined(VN_TRACE)
	if (!px) {
		printf("img: decode-fail why=malloc bytes=%lu\n", (unsigned long)raw);
		return -1;
	}
#else
	if (!px)
		return -1;
#endif
#if defined(__ORBIS__) && defined(VN_TRACE)
	if (lz4_decode(src, comp, px, (int)raw) != (int)raw) {
		printf("img: decode-fail why=lz4 comp=%d raw=%lu\n", comp, (unsigned long)raw);
		free(px);
		return -1;
	}
#else
	if (lz4_decode(src, comp, px, (int)raw) != (int)raw) {
		free(px);
		return -1;
	}
#endif
	return img_upload_true(img, px, fmt);
}
static int img_upload_true(Image *img, uint8_t *px, int fmt)
{
	int bpp = fmt == FMT_8888 ? 4 : 2;
	int upload_bpp = bpp;
	/* IMG1 guarda RGB565 canónico. El renderer PSP solo admite BGR565, así
	 * que abajo se intercambian los extremos antes de subir la textura; el
	 * renderer SDL de escritorio debe recibir el formato RGB original. */
	Uint32 sf = fmt == FMT_565    ? SDL_PIXELFORMAT_RGB565
	            : fmt == FMT_4444 ? SDL_PIXELFORMAT_RGBA4444
	                              : SDL_PIXELFORMAT_RGBA32;
	const uint8_t *upload = px;
	uint8_t *native = NULL;
	uint32_t *rgba = 0;
	SDL_Texture *t = NULL;
	SDL_Surface *surface;
	int slot = -1, i;
#if defined(__PSP__)
	if (fmt == FMT_565)
		sf = SDL_PIXELFORMAT_BGR565;
	else if (fmt == FMT_4444)
		sf = SDL_PIXELFORMAT_ABGR4444;
	if (fmt == FMT_565 || fmt == FMT_4444) {
		native = malloc((size_t)img->w * img->h * 2);
		if (native) {
			for (i = 0; i < (int)img->w * img->h; i++) {
				unsigned c = rd16(px + (size_t)i * 2), converted;
				if (fmt == FMT_565)
					converted = ((c & 31) << 11) | (c & 0x7e0) | (c >> 11);
				else
					converted =
					    ((c & 15) << 12) | ((c & 0x00f0) << 4) | ((c & 0x0f00) >> 4) | (c >> 12);
				native[i * 2] = (uint8_t)converted;
				native[i * 2 + 1] = (uint8_t)(converted >> 8);
			}
			upload = native;
		}
	}
#elif defined(_EE)
	/* CT16 del GS usa ABGR1555; RGBA4444 se expande a CT32 para conservar sus cuatro canales. */
	if (fmt == FMT_565) {
		sf = SDL_PIXELFORMAT_ABGR1555;
		native = malloc((size_t)img->w * img->h * 2);
		if (native) {
			for (i = 0; i < (int)img->w * img->h; i++) {
				unsigned c = rd16(px + (size_t)i * 2);
				unsigned r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
				unsigned converted = 0x8000 | (b << 10) | ((g >> 1) << 5) | r;
				native[i * 2] = (uint8_t)converted;
				native[i * 2 + 1] = (uint8_t)(converted >> 8);
			}
			upload = native;
		}
	} else if (fmt == FMT_4444) {
		sf = SDL_PIXELFORMAT_RGBA32;
		upload_bpp = 4;
	}
#if defined(_EE)
	else if (fmt == FMT_8888) {
		sf = SDL_PIXELFORMAT_RGBA32;
		upload_bpp = 4;
	}
	if (upload_bpp == 4) {
#else
	if (upload_bpp == 4 && fmt != FMT_8888) {
#endif
		rgba = malloc((size_t)img->w * img->h * 4);
		if (rgba) {
			for (i = 0; i < (int)img->w * img->h; i++)
				rgba[i] = upload_pixel(px + (size_t)i * bpp, fmt);
			upload = (const uint8_t *)rgba;
		}
	}
#endif
	if (!upload) {
		free(px);
		free(native);
		free(rgba);
		return -1;
	}
	t = SDL_CreateTexture(sdl_renderer(), sf, true_texture_access(img->w, img->h, upload_bpp), img->w, img->h);
	if (t && SDL_UpdateTexture(t, NULL, upload, img->w * upload_bpp) != 0) {
		SDL_DestroyTexture(t);
		t = NULL;
	}
	if (!t) {
		if (!rgba)
			rgba = malloc((size_t)img->w * img->h * 4);
		if (rgba) {
			for (i = 0; i < (int)img->w * img->h; i++)
				rgba[i] = upload_pixel(px + (size_t)i * bpp, fmt);
			surface = SDL_CreateRGBSurfaceWithFormatFrom(rgba, img->w, img->h, 32, img->w * 4,
			                                             SDL_PIXELFORMAT_RGBA32);
			if (surface) {
				t = SDL_CreateTextureFromSurface(sdl_renderer(), surface);
				SDL_FreeSurface(surface);
			}
		}
	}
	free(px);
	free(native);
	free(rgba);
#if defined(__ORBIS__) && defined(VN_TRACE)
	if (!t) {
		printf("img: decode-fail why=texture %dx%d fmt=%d (%s)\n", (unsigned)img->w, (unsigned)img->h, fmt,
		       SDL_GetError());
		return -1;
	}
#else
	if (!t)
		return -1;
#endif
	slot = texture_slot(t);
#if defined(__ORBIS__) && defined(VN_TRACE)
	if (slot < 0) {
		printf("img: decode-fail why=slots %dx%d\n", (unsigned)img->w, (unsigned)img->h);
		SDL_DestroyTexture(t);
		return -1;
	}
#else
	if (slot < 0) {
		SDL_DestroyTexture(t);
		return -1;
	}
#endif
	img->vram_x = (uint16_t)slot;
	img->loaded = 1;
	return 0;
}

int img_load(Image *img, const uint8_t *f, int n, int vx, int vy, int cy)
{
	uint32_t raw, comp;
	uint8_t *indices;
	uint32_t *pixels;
	uint32_t lut[256];
	SDL_Surface *surface;
	SDL_Renderer *r = sdl_renderer();
	int i, max, tail, fmt;

	(void)vx;
	(void)vy;
	(void)cy;
	img_forget(img);
#if defined(__ORBIS__) && defined(VN_TRACE)
	if (read_header(img, f, n) != 0) {
		printf("img: decode-fail why=header n=%d\n", n);
		return -1;
	}
#else
	if (read_header(img, f, n) != 0)
		return -1;
#endif
	tail = img_tail(f);
	fmt = img_fmt(f);
	raw = rd32(f + tail);
	comp = rd32(f + tail + 4);
	if (img->kind > 1 || !img->w) {
		img->loaded = 1;
		return 0;
	}
	max = max_texture_dim();
	if (max > 0 && (img->w > max || img->h > max))
		return img_load_big(img, f, n, vx, vy, cy);
	if (fmt != FMT_PAL)
		return img_load_true(img, (const uint8_t *)f + tail + 8, (int)comp, raw, fmt);
	if (raw != (uint32_t)img->w * img->h || comp > (uint32_t)(n - tail - 8))
		return -1;
	indices = malloc(raw);
	pixels = malloc((size_t)img->w * img->h * 4);
	if (!indices || !pixels) {
		free(indices);
		free(pixels);
		return -1;
	}
	if (lz4_decode(f + tail + 8, (int)comp, indices, (int)raw) != (int)raw) {
		free(indices);
		free(pixels);
		return -1;
	}
	pal_lut(f + 24, img->flags, lut);
	for (i = 0; i < (int)raw; i++)
		pixels[i] = lut[indices[i]];
	surface = SDL_CreateRGBSurfaceWithFormatFrom(pixels, img->w, img->h, 32, img->w * 4, SDL_PIXELFORMAT_RGBA32);
	if (surface) {
		int slot;
		for (slot = 1; slot < BIG_SLOT && textures[slot]; slot++)
			;
		if (slot < BIG_SLOT) {
			textures[slot] = SDL_CreateTextureFromSurface(r, surface);
			/* si la subida falla (fuera de VRAM) la imagen no esta cargada: darla por buena dibujaria una textura nula */
			if (textures[slot])
				img->vram_x = (uint16_t)slot;
			else
				textures[slot] = NULL;
		}
		SDL_FreeSurface(surface);
	}
	free(indices);
	free(pixels);
	img->loaded = img->vram_x > 0;
	return img->loaded ? 0 : -1;
}
void img_release(Image *img)
{
	img_forget(img);
	img->loaded = 0;
}
static SDL_Texture *tex(const Image *i)
{
	return i->vram_x < 4096 ? textures[i->vram_x] : NULL;
}
static void draw_ex(const Image *i, int l, int x, int y, int flip, int zoom, int r, int g, int b, int angle, int alpha)
{
	int fw = i->full_w, scale = (i->flags & IMG_HALF) ? 2 : 1;
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	int fmt = (i->flags >> FMT_SHIFT) & FMT_MASK;
	/* El alfa propio de RGBA y el color transparente no son el flag PS1 de mezcla al 50 %; solo en los ports HD. */
	int blend = (i->flags & (1 | IMG_TRANSLUCENT)) != 0 || fmt == FMT_4444 || fmt == FMT_8888 || alpha < 255;
#elif defined(__vita__) || defined(__PSP__)
	int fmt = (i->flags >> FMT_SHIFT) & FMT_MASK;
	/* Vita y PSP usan alfa por texel en RGBA4444/8888, como el backend PS2. */
	int blend = (i->flags & (1 | IMG_TRANSLUCENT)) != 0 || fmt == FMT_4444 || fmt == FMT_8888;
#else
	int blend = (i->flags & IMG_TRANSLUCENT) != 0;
#endif
	BigRec *big = big_of(i);
#if defined(_EE)
	int fmt = (i->flags >> FMT_SHIFT) & FMT_MASK;
	/* IMG1 RGBA4444/8888 trae alfa por texel en todos los sprites, independiente del bit STP de PS1. */
	blend |= fmt == FMT_4444 || fmt == FMT_8888 || (fmt == FMT_PAL && (i->flags & 1));
#endif
	if (!i->loaded)
		return;
	if (big && big->tiles) {
		int n;
		for (n = 0; n < big->tile_count; n++) {
			Image *tile = &big->tiles[n];
			Image part = *tile;
			int dx = (tile->x - i->x) * zoom / 64;
			int dy = (tile->y - i->y) * zoom / 64;
			if (flip)
				dx = -dx - tile->w * zoom / 64;
			if (angle) {
				double a = angle * 3.14159265358979323846 / 180.0;
				int cx = dx + tile->w * zoom / 128, cy = dy + tile->h * zoom / 128;
				int ox = i->w * zoom / 128, oy = i->h * zoom / 128;
				dx = ox + (int)(cx * cos(a) - cy * sin(a)) - tile->w * zoom / 128;
				dy = oy + (int)(cx * sin(a) + cy * cos(a)) - tile->h * zoom / 128;
			}
			/* dx/dy ya colocan el mosaico dentro de la imagen completa; sus offsets de atlas no se deben
			 * volver a sumar al emitir la textura individual. */
			part.x = part.y = 0;
			part.full_w = part.w;
			part.full_h = part.h;
			draw_ex(&part, l, x + dx, y + dy, flip, zoom, r, g, b, angle, alpha);
		}
		return;
	}
	if (big && big->idx) {
		img_draw_big(i, l, x, y);
		return;
	}
	if (i->kind == 2) {
		video_rect(l, x, y, i->full_w * zoom / 64, i->full_h * zoom / 64, i->solid[0], i->solid[1], i->solid[2],
		           0);
		return;
	}
	if (i->kind == 3)
		return;
	if (scale == 2) {
		zoom *= 2;
		fw = (i->full_w + 1) / 2;
	}
	sdl_draw_texture(tex(i), l, x + (flip ? (fw - i->x - i->w) * zoom / 64 : i->x * zoom / 64),
	                 y + i->y * zoom / 64, i->w, i->h, 0, 0, i->w, i->h, r * img_brightness / 256,
	                 g * img_brightness / 256, b * img_brightness / 256, blend, flip, zoom, angle, i->vram_x,
	                 alpha);
}
void img_draw_ex(const Image *i, int l, int x, int y, int flip, int zoom, int r, int g, int b)
{
	draw_ex(i, l, x, y, flip, zoom, r, g, b, 0, 255);
}
void img_draw(const Image *i, int l, int x, int y)
{
	img_draw_ex(i, l, x, y, 0, 64, 128, 128, 128);
}
void img_draw_flip(const Image *i, int l, int x, int y, int f)
{
	img_draw_ex(i, l, x, y, f, 64, 128, 128, 128);
}
void img_draw_ex_rot(const Image *i, int l, int x, int y, int f, int z, int r, int g, int b, int a)
{
	draw_ex(i, l, x, y, f, z, r, g, b, a, 255);
}
void img_draw_ex_alpha_rot(const Image *i, int l, int x, int y, int f, int z, int r, int g, int b, int angle, int alpha)
{
	draw_ex(i, l, x, y, f, z, r, g, b, angle, alpha);
}
#if defined(__ORBIS__)
/* Frame de nueve partes: las esquinas conservan su tamano y los centros se estiran por eje. Lo usa la interfaz
 * del original a 1920x1080 (gui.rpy:247, Borders(150, 8, 150, 8)); espejo de rsx_img_frame de PS3. */
void sdl_img_frame(const Image *i, int layer, int x, int y, int w, int h, int left, int top, int right, int bottom)
{
	int sx[4] = {0, left, i->full_w - right, i->full_w};
	int sy[4] = {0, top, i->full_h - bottom, i->full_h};
	int dx[4] = {x, x + left, x + w - right, x + w};
	int dy[4] = {y, y + top, y + h - bottom, y + h};
	int row, col, fmt = (i->flags >> FMT_SHIFT) & FMT_MASK;
	int blend = (i->flags & (1 | IMG_TRANSLUCENT)) != 0 || fmt == FMT_4444 || fmt == FMT_8888;
	int bright = 128 * img_brightness / 256;
	SDL_Texture *texture = tex(i);

	if (!i->loaded || i->kind > 1 || i->big || !texture || left < 0 || top < 0 || right < 0 || bottom < 0 ||
	    left + right >= i->full_w || top + bottom >= i->full_h || w < left + right || h < top + bottom)
		return;
	for (row = 0; row < 3; row++) {
		for (col = 0; col < 3; col++) {
			/* IMG1 puede haber recortado transparencia: intersectar en coordenadas logicas. */
			int x0 = sx[col] > i->x ? sx[col] : i->x;
			int y0 = sy[row] > i->y ? sy[row] : i->y;
			int x1 = sx[col + 1] < i->x + i->w ? sx[col + 1] : i->x + i->w;
			int y1 = sy[row + 1] < i->y + i->h ? sy[row + 1] : i->y + i->h;
			int tx0, ty0, tx1, ty1;

			if (x0 >= x1 || y0 >= y1)
				continue;
			tx0 = dx[col] + (x0 - sx[col]) * (dx[col + 1] - dx[col]) / (sx[col + 1] - sx[col]);
			tx1 = dx[col] + (x1 - sx[col]) * (dx[col + 1] - dx[col]) / (sx[col + 1] - sx[col]);
			ty0 = dy[row] + (y0 - sy[row]) * (dy[row + 1] - dy[row]) / (sy[row + 1] - sy[row]);
			ty1 = dy[row] + (y1 - sy[row]) * (dy[row + 1] - dy[row]) / (sy[row + 1] - sy[row]);
			if (tx0 >= tx1 || ty0 >= ty1)
				continue;
			sdl_draw_texture(texture, layer, tx0, ty0, tx1 - tx0, ty1 - ty0, x0 - i->x, y0 - i->y, x1 - x0,
			                 y1 - y0, bright, bright, bright, blend, 0, 64, 0, i->vram_x, 255);
		}
	}
}
#endif
int img_load_big(Image *img, const uint8_t *f, int n, int x, int y, int c)
{
	BigRec *rec;
	uint32_t raw, comp;
	int tail = img_tail(f), fmt = img_fmt(f), bpp = fmt == FMT_PAL ? 1 : fmt == FMT_8888 ? 4 : 2;

	(void)x;
	(void)y;
	(void)c;
	if (read_header(img, f, n) != 0)
		return -1;
	if (img->kind > 1 || !img->w)
		return -1;
	raw = rd32(f + tail);
	comp = rd32(f + tail + 4);
#if defined(__ORBIS__) && defined(VN_TRACE)
	if (raw != (uint32_t)img->w * img->h * bpp || raw > BIG_RAW_MAX || comp > (uint32_t)(n - tail - 8)) {
		printf("img: decode-fail why=big raw=%lu tope=%u comp=%lu n=%d w=%u h=%u\n", (unsigned long)raw,
		       (unsigned)BIG_RAW_MAX, (unsigned long)comp, n, (unsigned)img->w, (unsigned)img->h);
		return -1;
	}
#else
	if (raw != (uint32_t)img->w * img->h * bpp || raw > BIG_RAW_MAX || comp > (uint32_t)(n - tail - 8))
		return -1;
#endif
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* En HD el perfil es RGBA8888 opaco o con alfa por texel: en mosaicos, como los solidos (el camino de
	 * ventana guardaria el bitmap entero en RAM ademas de la textura). */
	if (img->kind == 1 || IMG_TILE_LARGE_OPAQUE || fmt == FMT_8888) {
#else
	if (img->kind == 1 || IMG_TILE_LARGE_OPAQUE) {
#endif
		uint8_t *pixels;
		uint32_t lut[256];
		int tile_fmt = fmt == FMT_PAL ? FMT_8888 : fmt;
		int tile_bpp = fmt == FMT_PAL ? 4 : bpp;
		int cols = (img->w + 511) / 512, rows = (img->h + 511) / 512;
		int count = cols * rows, tx, ty, k = 0;
		pixels = malloc(raw);
		if (!pixels || lz4_decode(f + tail + 8, (int)comp, pixels, (int)raw) != (int)raw) {
			free(pixels);
			return -1;
		}
		rec = big_free_slot();
		if (!rec) {
			free(pixels);
			return -1;
		}
		memset(rec, 0, sizeof(*rec));
		rec->owner = img;
		rec->tiles = calloc((size_t)count, sizeof(*rec->tiles));
		if (!rec->tiles) {
			free(pixels);
			memset(rec, 0, sizeof(*rec));
			return -1;
		}
		rec->tile_count = count;
		if (fmt == FMT_PAL)
			pal_lut(f + 24, img->flags, lut);
		for (ty = 0; ty < img->h; ty += 512)
			for (tx = 0; tx < img->w; tx += 512) {
				Image *tile = &rec->tiles[k++];
				int tw = img->w - tx < 512 ? img->w - tx : 512;
				int th = img->h - ty < 512 ? img->h - ty : 512;
				uint8_t *part = malloc((size_t)tw * th * tile_bpp);
				int row, col;
				if (!part) {
					free(pixels);
					big_drop(rec);
					return -1;
				}
				for (row = 0; row < th; row++) {
					const uint8_t *srcrow = pixels + ((size_t)(ty + row) * img->w + tx) * bpp;
					uint8_t *dstrow = part + (size_t)row * tw * tile_bpp;
					if (fmt == FMT_PAL) {
						for (col = 0; col < tw; col++)
							((uint32_t *)dstrow)[col] = lut[srcrow[col]];
					} else {
						memcpy(dstrow, srcrow, (size_t)tw * bpp);
					}
				}
				*tile = *img;
				tile->x = (uint16_t)(img->x + tx);
				tile->y = (uint16_t)(img->y + ty);
				tile->w = (uint16_t)tw;
				tile->h = (uint16_t)th;
				tile->loaded = tile->big = 0;
				tile->vram_x = 0;
				if (img_upload_true(tile, part, tile_fmt) != 0) {
					free(pixels);
					big_drop(rec);
					return -1;
				}
			}
		free(pixels);
		img->vram_x = (uint16_t)(BIG_SLOT + (rec - bigs));
		img->big = 1;
		img->loaded = 1;
		return 0;
	}
	rec = big_free_slot();
	if (!rec)
		return -1; /* sin hueco: mejor no dibujarla que robar los datos de otra que sigue en pantalla */
	rec->idx = malloc(raw);
	if (!rec->idx)
		return -1;
	if (lz4_decode(f + tail + 8, (int)comp, rec->idx, (int)raw) != (int)raw) {
		free(rec->idx);
		memset(rec, 0, sizeof(*rec));
		return -1;
	}
	rec->owner = img;
	rec->fmt = (uint8_t)fmt;
#if defined(_EE)
	if (fmt == FMT_565) {
		/* Una vez al cargar, a ABGR1555: convertir la ventana en cada cuadro del Pan costaba ~48 ms. */
		uint16_t *px = (uint16_t *)(void *)rec->idx;
		uint32_t k, count = raw / 2;
		for (k = 0; k < count; k++) {
			unsigned c = px[k];
			px[k] = (uint16_t)(0x8000 | ((c & 31) << 10) | ((c >> 1) & 0x03e0) | (c >> 11));
		}
	}
#endif
	if (fmt == FMT_PAL)
		pal_lut(f + 24, img->flags, rec->lut);
	img->vram_x = (uint16_t)(BIG_SLOT + (rec - bigs));
	img->big = 1;
	img->loaded = 1;
#ifdef VN_TRACE
	printf("img: big %ux%u (ventana %dx%d, textura max %d)\n", (unsigned)img->w, (unsigned)img->h, BIG_WIN_W,
	       BIG_WIN_H, max_texture_dim());
#endif
	return 0;
}
#if defined(_EE)
/* Copia de 8 en 8 bytes con origen sin alinear (LDL/LDR del EE); el destino es memoria de textura, alineada. */
typedef struct __attribute__((packed)) {
	uint64_t value;
} Unaligned64;

static void copy_words(uint8_t *dst, const uint8_t *src, int bytes)
{
	uint64_t *out = (uint64_t *)(void *)dst;
	const Unaligned64 *in = (const Unaligned64 *)(const void *)src;
	int words = bytes / 8, i;

	for (i = 0; i < words; i++)
		out[i] = in[i].value;
	for (i = words * 8; i < bytes; i++)
		dst[i] = src[i];
}

/* Panoramica de 16 bits en PS2. La textura (PS2_WIN_W x PS2_WIN_H, 1 MB de VRAM) guarda mas imagen que la vista y
 * solo se vuelve a llenar cuando la vista sale de ella, hacia donde avanza el Pan: subir la vista en cada cuadro
 * (460 KB) no cabia en los 16 ms junto con la musica y el desplazamiento iba a 40-50 fps. El bitmap ya esta en el
 * formato de la textura (img_load_big). Sin SDL_UpdateTexture: con origen impar su memcpy va byte por byte. */
static void draw_big_ps2(BigRec *rec, const Image *img, int l, int sx, int sy, int ox, int oy, int cw, int ch)
{
	int scale = (img->flags & IMG_HALF) ? 2 : 1;
	int ww = img->w < PS2_WIN_W ? img->w : PS2_WIN_W, wh = img->h < PS2_WIN_H ? img->h : PS2_WIN_H;
	int tone = 128 * img_brightness / 256;

	if (rec->win_w != ww || rec->win_h != wh || ox < rec->win_x || oy < rec->win_y || ox + cw > rec->win_x + ww ||
	    oy + ch > rec->win_y + wh) {
		SDL_Rect area = {0, 0, ww, wh};
		int fresh = rec->win_w != ww || rec->win_h != wh, row, pitch;
		int nx = fresh || ox == rec->view_x ? ox - (ww - cw) / 2 : ox > rec->view_x ? ox : ox + cw - ww;
		int ny = fresh || oy == rec->view_y ? oy - (wh - ch) / 2 : oy > rec->view_y ? oy : oy + ch - wh;
		void *locked;

		nx = nx > img->w - ww ? img->w - ww : nx;
		ny = ny > img->h - wh ? img->h - wh : ny;
		nx = nx < 0 ? 0 : nx;
		ny = ny < 0 ? 0 : ny;
		if (SDL_LockTexture(rec->window, &area, &locked, &pitch) != 0)
			return;
		for (row = 0; row < wh; row++)
			copy_words((uint8_t *)locked + (size_t)row * pitch,
			           rec->idx + ((size_t)(ny + row) * img->w + nx) * 2, ww * 2);
		SDL_UnlockTexture(rec->window);
		rec->win_x = nx;
		rec->win_y = ny;
		rec->win_w = ww;
		rec->win_h = wh;
	}
	rec->view_x = ox;
	rec->view_y = oy;
	sdl_draw_texture(rec->window, l, sx, sy, cw, ch, ox - rec->win_x, oy - rec->win_y, cw, ch, tone, tone, tone, 0,
	                 0, 64 * scale, 0, img->vram_x, 255);
}
#endif

void img_draw_big(const Image *img, int l, int x, int y)
{
	uint32_t *dst;
	uint16_t *dst16;
	const uint8_t *src;
	SDL_Rect area;
	BigRec *rec;
	Image win;
	int ox, oy, cw, ch, row, col;
	int scale = (img->flags & IMG_HALF) ? 2 : 1;
	int win_w = BIG_WIN_W / scale + (scale > 1 ? 1 : 0);
	int win_h = BIG_WIN_H / scale + (scale > 1 ? 1 : 0);

	rec = big_of(img);
	if (!img->loaded || !rec) {
#ifdef VN_TRACE
		/* una vez: sin indices la panoramica no se dibuja y el log se llenaria cada cuadro */
		static int warned;
		if (!warned) {
			warned = 1;
			printf("img: big %ux%u sin indices (frame %d)\n", (unsigned)img->w, (unsigned)img->h,
			       video_frames());
		}
#endif
		return;
	}
	if (rec->tiles) {
		draw_ex(img, l, x, y, 0, 64, 128, 128, 128, 0, 255);
		return;
	}
	if (!win_texture(rec))
		return;
	cw = img->w < win_w ? img->w : win_w;
	ch = img->h < win_h ? img->h : win_h;
	/* esquina de la ventana dentro del bitmap: la parte de la imagen que cae en pantalla */
	ox = (-x - img->x * scale) > 0 ? (-x - img->x * scale) / scale : 0;
	oy = (-y - img->y * scale + VIEW_Y) > 0 ? (-y - img->y * scale + VIEW_Y) / scale : 0;
	if (ox > img->w - cw)
		ox = img->w - cw;
	if (oy > img->h - ch)
		oy = img->h - ch;
	if (ox < 0)
		ox = 0;
	if (oy < 0)
		oy = 0;

#if defined(_EE)
	if (rec->window_bpp == 2) {
		draw_big_ps2(rec, img, l, x + img->x * scale + ox * scale, y + img->y * scale + oy * scale, ox, oy, cw,
		             ch);
		return;
	}
#endif
	if (ox != rec->win_x || oy != rec->win_y || cw != rec->win_w || ch != rec->win_h) {
		int bpp = rec->fmt == FMT_PAL ? 1 : rec->fmt == FMT_8888 ? 4 : 2;
		for (row = 0; row < ch; row++) {
			src = rec->idx + ((size_t)(oy + row) * img->w + ox) * bpp;
			if (rec->window_bpp == 2 && rec->fmt != FMT_PAL && rec->fmt != FMT_8888) {
				dst16 = big_win.native16 + (size_t)row * BIG_WIN_W;
				if (rec->fmt == FMT_565) {
					for (col = 0; col < cw; col++) {
						unsigned c = rd16(src + (size_t)col * 2);
						dst16[col] = (uint16_t)(((c & 31) << 11) | (c & 0x7e0) | (c >> 11));
					}
				} else {
					memcpy(dst16, src, (size_t)cw * sizeof(*dst16));
				}
			} else {
				dst = big_win.rgba32 + (size_t)row * BIG_WIN_W;
				if (rec->fmt == FMT_PAL) {
					for (col = 0; col < cw; col++)
						dst[col] = rec->lut[src[col]];
				} else {
					for (col = 0; col < cw; col++)
						dst[col] = true_pixel(src + (size_t)col * bpp, rec->fmt);
				}
			}
		}
		area = (SDL_Rect){0, 0, cw, ch};
		if (SDL_UpdateTexture(rec->window, &area,
		                      rec->window_bpp == 2 ? (const void *)big_win.native16
		                                           : (const void *)big_win.rgba32,
		                      BIG_WIN_W * rec->window_bpp) != 0)
			return;
		rec->win_x = ox;
		rec->win_y = oy;
		rec->win_w = cw;
		rec->win_h = ch;
	}
	win = *img;
	win.big = 0;
	win.x = 0;
	win.y = 0;
	win.w = (uint16_t)cw;
	win.h = (uint16_t)ch;
	win.full_w = (uint16_t)(cw * scale);
	win.full_h = (uint16_t)(ch * scale);
	img_draw(&win, l, x + img->x * scale + ox * scale, y + img->y * scale + oy * scale);
}
#else
typedef int ps3_rsx_sdl_img_stub;
#endif
