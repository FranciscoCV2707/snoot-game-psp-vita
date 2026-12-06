#include "save.h"
#include "sdl_target.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_EE)
#include <libmc.h>
#include "ps2_icon.h"
/* icon.sys y el icono 3D: sin ellos el navegador de la consola muestra la partida como "datos corruptos". */
static void ps2_mc_put(const char *name, const unsigned char *data, size_t size)
{
	char p[64];
	FILE *f;
	snprintf(p, sizeof(p), "mc0:/SNOOTGAME/%s", name);
	f = fopen(p, "rb");
	if (f) {
		/* Solo se reescribe si cambio (otra version del port): escribir en la tarjeta es lento. */
		static unsigned char old[sizeof(ps2_icon_icn)];
		size_t got = fread(old, 1, sizeof(old), f);
		int more = fgetc(f) != EOF;
		fclose(f);
		if (got == size && !more && !memcmp(old, data, size))
			return;
	}
	f = fopen(p, "wb");
	if (!f)
		return;
	fwrite(data, 1, size, f);
	fclose(f);
}
static void ps2_mc_icon(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	ps2_mc_put("icon.sys", ps2_icon_sys, sizeof(ps2_icon_sys));
	ps2_mc_put(PS2_ICON_FILE, ps2_icon_icn, sizeof(ps2_icon_icn));
}
/* rom0:MCMAN no deja usar mc0: hasta que libmc detecta la tarjeta, y solo crea carpetas por su propia RPC. */
static int ps2_mc_ready(int create)
{
	static int started;
	int type = 0, free_kb = 0, format = 0, result = 0;
	static int reported;
	if (!started) {
		if (mcInit(MC_TYPE_MC) < 0)
			return 0;
		started = 1;
	}
	mcGetInfo(0, 0, &type, &free_kb, &format);
	mcSync(0, NULL, &result);
	if (!reported) {
		reported = 1;
		printf("save: PS2 mc0 result=%d type=%d free=%d format=%d\n", result, type, free_kb, format);
		fflush(stdout);
	}
	/* -1 = tarjeta recien detectada (valida); por debajo, no hay tarjeta. `format` solo lo rellena XMCSERV:
	 * con el MCSERV de la ROM una tarjeta sin formato se queda en el fallo de escritura. */
	if (result < -1 || type != MC_TYPE_PS2)
		return 0;
	if (create) {
		mcMkDir(0, 0, "/SNOOTGAME");
		mcSync(0, NULL, &result);
		ps2_mc_icon();
	}
	return 1;
}
#endif

static char dir[512] = SDL_TARGET_SAVE_DIR;
#if defined(__PSL1GHT__)
/* /dev_hdd0/game/SNOT00001/USRDIR puede existir sin la subcarpeta save: se crean
 * todos los niveles, porque mkdir() de PSL1GHT solo crea un nivel por llamada. */
static void ps3_ensure_save_dir(void)
{
	char tmp[512];
	char *p;
	snprintf(tmp, sizeof(tmp), "%s", dir);
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0777);
			*p = '/';
		}
	}
	mkdir(tmp, 0777);
}
#endif
static unsigned seq;
static int last = -1;
static unsigned checksum(const uint8_t *p)
{
	unsigned s = 0x5a17;
	int i;
	for (i = SAVE_CONTROL_BYTES; i < SAVE_DATA_BYTES; i++)
		s = s * 33 + p[i];
	return s;
}
static void path(char *out, size_t n, int copy)
{
	const char *p = getenv("VN_SAVE_DIR");
	char base[512];
	if (p && *p)
		snprintf(dir, sizeof(dir), "%s", p);
	else if (SDL_TARGET_FIND_GAME_BASE(base, sizeof(base)))
		snprintf(dir, sizeof(dir), "%s/SAVE", base);
	snprintf(out, n, "%s/save%c.bin", dir, copy ? 'B' : 'A');
}
void save_set_icon(const uint8_t *p)
{
	(void)p;
}
#if SDL_TARGET_HD_PORT
/* 18 ranuras HD (engine/app/main.c): las 3 primeras conservan su sitio para que las partidas
 * viejas sigan cargando; mantener igual que SAVE_DATA_BYTES_HD de main.c. */
#define SAVE_DATA_BYTES_HD (SAVE_DATA_BYTES + 15 * 1024)

static unsigned checksum_hd(const uint8_t *p)
{
	unsigned s = 0x5a17;
	int i;

	for (i = SAVE_CONTROL_BYTES; i < SAVE_DATA_BYTES_HD; i++)
		s = s * 33 + p[i];
	return s;
}
#endif
static int readcopy(int copy, uint8_t *d, unsigned *number)
{
	char p[600];
	FILE *f;
#if SDL_TARGET_HD_PORT
	uint8_t block[SAVE_DATA_BYTES_HD];
	size_t got;
#else
	uint8_t block[SAVE_DATA_BYTES];
#endif
	unsigned saved, stored;
	path(p, sizeof(p), copy);
	f = fopen(p, "rb");
	if (!f)
		return -1;
#if SDL_TARGET_HD_PORT
	got = fread(block, 1, sizeof(block), f);
	fclose(f);
	if (got != sizeof(block) && got != SAVE_DATA_BYTES)
		return -1;
	if (got == SAVE_DATA_BYTES)
		memset(block + got, 0, sizeof(block) - got);
#else
	if (fread(block, 1, sizeof(block), f) != sizeof(block)) {
		fclose(f);
		return -1;
	}
	fclose(f);
#endif
	memcpy(&saved, block + 4, 4);
	memcpy(&stored, block + 8, 4);
#if SDL_TARGET_HD_PORT
	if (memcmp(block, "SNS1", 4))
		return -1;
	if (got == SAVE_DATA_BYTES) {
		if (checksum(block) != stored)
			return -1;
	} else if (checksum_hd(block) != stored) {
		return -1;
	}
#else
	if (memcmp(block, "SNS1", 4) || checksum(block) != stored)
		return -1;
#endif
	*number = saved;
	memcpy(d, block, sizeof(block));
	return 0;
}
SaveResult save_read(uint8_t *d)
{
	char p[600];
	unsigned a = 0, b = 0;
#if SDL_TARGET_HD_PORT
	uint8_t other[SAVE_DATA_BYTES_HD];
#else
	uint8_t other[SAVE_DATA_BYTES];
#endif
	int ra, rb;
#if defined(_EE)
	if (!getenv("VN_SAVE_DIR") && !strncmp(dir, "mc0:", 4) && !ps2_mc_ready(0))
		return SAVE_NO_CARD;
#endif
	path(p, sizeof(p), 0);
#if defined(__PSL1GHT__)
	ps3_ensure_save_dir();
#endif
	ra = readcopy(0, d, &a);
	rb = readcopy(1, other, &b);
	if (ra && rb)
		return SAVE_NO_FILE;
	if (!rb && (ra || b > a)) {
		memcpy(d, other, sizeof(other));
		seq = b;
		last = 1;
	} else {
		seq = a;
		last = 0;
	}
	return SAVE_OK;
}
SaveResult save_write(uint8_t *d)
{
	char p[600], folder[600];
	FILE *f;
	int copy = last == 0 ? 1 : 0;
#if defined(_EE)
	if (!getenv("VN_SAVE_DIR") && !strncmp(dir, "mc0:", 4) && !ps2_mc_ready(1))
		return SAVE_NO_CARD;
#endif
	memcpy(d, "SNS1", 4);
	++seq;
	memcpy(d + 4, &seq, 4);
	{
#if SDL_TARGET_HD_PORT
		unsigned c = checksum_hd(d);
#else
		unsigned c = checksum(d);
#endif
		memcpy(d + 8, &c, 4);
		memset(d + 12, 0, 4);
	}
	path(p, sizeof(p), copy);
#if defined(__PSL1GHT__)
	ps3_ensure_save_dir();
#endif
	snprintf(folder, sizeof(folder), "%s", p);
	{
		char *slash = strrchr(folder, '/');
		if (slash) {
			*slash = 0;
#if defined(__ORBIS__) || defined(__PROSPERO__)
			/* En una instalación nueva pueden faltar también los directorios padre. */
			for (char *separator = folder + 1; *separator; separator++) {
				if (*separator == '/') {
					*separator = '\0';
					make_dir(folder);
					*separator = '/';
				}
			}
#endif
			make_dir(folder);
		}
	}
	f = fopen(p, "wb");
	if (!f)
		return SAVE_WRITE_ERROR;
#if SDL_TARGET_HD_PORT
	if (fwrite(d, 1, SAVE_DATA_BYTES_HD, f) != SAVE_DATA_BYTES_HD) {
#else
	if (fwrite(d, 1, SAVE_DATA_BYTES, f) != SAVE_DATA_BYTES) {
#endif
		fclose(f);
		return SAVE_WRITE_ERROR;
	}
#if SDL_TARGET_HD_PORT
	if (fclose(f) != 0)
		return SAVE_WRITE_ERROR;
#else
	fclose(f);
#endif
	last = copy;
	return SAVE_OK;
}

#if SDL_TARGET_HD_PORT
/* T-1017 ThumbStart (lo prueba tests/test_save_thumbs.py: no mover estas marcas) */
static void ensure_parent(const char *p)
{
	char folder[600];
	char *slash;

	snprintf(folder, sizeof(folder), "%s", p);
	slash = strrchr(folder, '/');
	if (!slash)
		return;
	*slash = 0;
#if defined(__ORBIS__) || defined(__PROSPERO__)
	for (char *separator = folder + 1; *separator; separator++) {
		if (*separator == '/') {
			*separator = 0;
			make_dir(folder);
			*separator = '/';
		}
	}
#endif
	make_dir(folder);
}

static void save_dir(char *out, size_t n)
{
	const char *p = getenv("VN_SAVE_DIR");
	char base[512];

	if (p && *p)
		snprintf(out, n, "%s", p);
	else if (SDL_TARGET_FIND_GAME_BASE(base, sizeof(base)))
		snprintf(out, n, "%s/SAVE", base);
}

void save_thumb_path(int slot, char *out, size_t n)
{
	save_dir(dir, sizeof(dir));
	if (!dir[0])
		snprintf(dir, sizeof(dir), "%s", SDL_TARGET_SAVE_DIR);
	snprintf(out, n, "%s/thumb%02d.bin", dir, slot);
}

/* Enmarca RGB565 como IMG1 válido sin compresor: una sola secuencia LZ4 todo-literales (engine/core/lz4.c la
 * acepta: la última secuencia puede traer solo literales). Devuelve el total o 0 si no cabe. */
size_t save_thumb_frame(const uint8_t *px, int w, int h, uint8_t *out)
{
	size_t raw, extra, total;

	if (!px || !out || w < 16 || h < 16 || w > 512 || h > 512 || (w & 1))
		return 0;
	raw = (size_t)w * h * 2;
	if (raw <= 15)
		return 0;
	out[0] = 'I';
	out[1] = 'M';
	out[2] = 'G';
	out[3] = '1';
	out[4] = 1;
	out[5] = 1 << 3;
	out[6] = (uint8_t)w;
	out[7] = (uint8_t)(w >> 8);
	out[8] = (uint8_t)h;
	out[9] = (uint8_t)(h >> 8);
	memset(out + 10, 0, 4);
	out[14] = (uint8_t)w;
	out[15] = (uint8_t)(w >> 8);
	out[16] = (uint8_t)h;
	out[17] = (uint8_t)(h >> 8);
	memset(out + 18, 0, 6);
	out[24] = (uint8_t)raw;
	out[25] = (uint8_t)(raw >> 8);
	out[26] = (uint8_t)(raw >> 16);
	out[27] = (uint8_t)(raw >> 24);
	extra = (raw - 15) / 255 + 1;
	out[32] = 0xf0;
	memset(out + 33, 0xff, extra - 1);
	out[32 + extra] = (uint8_t)((raw - 15) - (extra - 1) * 255);
	memcpy(out + 33 + extra, px, raw);
	total = 33 + extra + raw;
	out[28] = (uint8_t)(total - 32);
	out[29] = (uint8_t)((total - 32) >> 8);
	out[30] = (uint8_t)((total - 32) >> 16);
	out[31] = (uint8_t)((total - 32) >> 24);
	return total;
}

/* Guarda la miniatura junto a las copias A/B, en un fichero por ranura (el formato de 23296 no cambia). */
SaveResult save_thumb_write(int slot, const uint8_t *px, int w, int h)
{
	char p[600];
	char temp[600];
	uint8_t *file;
	size_t total;
	FILE *f;
	int path_len;

	if (slot < 0 || slot > 99)
		return SAVE_WRITE_ERROR;
	file = malloc((size_t)512 * 512 * 2 + 4096);
	if (!file)
		return SAVE_WRITE_ERROR;
	total = save_thumb_frame(px, w, h, file);
	if (!total) {
		free(file);
		return SAVE_WRITE_ERROR;
	}
	save_thumb_path(slot, p, sizeof(p));
	path_len = snprintf(temp, sizeof(temp), "%s.tmp", p);
	if (path_len < 0 || (size_t)path_len >= sizeof(temp)) {
		free(file);
		return SAVE_WRITE_ERROR;
	}
#if defined(__PSL1GHT__)
	ps3_ensure_save_dir();
#endif
	ensure_parent(p);
	f = fopen(temp, "wb");
	if (!f) {
		free(file);
		return SAVE_WRITE_ERROR;
	}
	if (fwrite(file, 1, total, f) != total) {
		fclose(f);
		remove(temp);
		free(file);
		return SAVE_WRITE_ERROR;
	}
	free(file);
	if (fclose(f) != 0) {
		remove(temp);
		return SAVE_WRITE_ERROR;
	}
#if defined(_WIN32)
	if (remove(p) != 0 && errno != ENOENT) {
		remove(temp);
		return SAVE_WRITE_ERROR;
	}
#endif
	if (rename(temp, p) != 0) {
		remove(temp);
		return SAVE_WRITE_ERROR;
	}
	return SAVE_OK;
}
/* T-1017 ThumbEnd */
#endif
