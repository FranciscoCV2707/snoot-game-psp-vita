#include "res.h"
#include "cd.h"
#include "sdl_target.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__PSP__) && defined(VN_TRACE)
#include <malloc.h>
#include <pspsysmem.h>
#include <vramalloc.h>
#endif

extern void img_release(Image *img);

/* Techo de la lectura en heap para un perfil: Vita (960x544 en RGBA8888) son 2 MB crudos y el container llega
 * comprimido; 8 MB deja margen sin aceptar basura. Por encima de esto la imagen se da por inexistente. En los
 * puertos HD caben panoramicas (I0004 del perfil ps4: 7968x2296, 7,9 MB en disco) y el techo sube con ellas. */
#ifndef RES_HEAP_MAX
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
#define RES_HEAP_MAX (128 * 1024 * 1024)
#else
#define RES_HEAP_MAX (8 * 1024 * 1024)
#endif
#endif

/* Cache de imagenes acotado (SDL_TARGET_RES_CACHE) con desalojo por escena, como el res.c de platforms/ps1: lo que
 * se toco en la escena actual (res_touch) no se desaloja; si hace falta sitio para dibujar tambien sirve lo que no
 * se dibujo en este cuadro ni en el anterior (res_tick cuenta los cuadros). Los ids que no existen quedan marcados
 * en `missing` (1 bit por id de 16 bits) para no reabrir el archivo cada vez que se piden. */
#define RES_IDS 0x10000
#if defined(VN_PSP_NATIVE_MENU) && !defined(SDL_TARGET_RES_BYTES)
#define SDL_TARGET_RES_BYTES (3932160u) /* 3,75 MiB: deja espacio para cargar las capas finales y sus temporales */
#endif

typedef struct {
	int id; /* 0 = libre; si no, id de la imagen + 1 */
	Image image;
	uint32_t last_use;  /* ultima escena en que se pidio (res_get o res_touch) */
	uint32_t last_draw; /* ultimo cuadro de res_get; 0 si solo se precargo */
	uint8_t snapshot_pinned;
	uint32_t bytes; /* cota de almacenamiento de textura o bitmap grande; no solo píxeles visibles */
} Entry;

static Entry cache[SDL_TARGET_RES_CACHE];
static uint8_t missing[RES_IDS / 8];
static uint32_t scene_now = 1, draw_clock = 2;
#ifdef SDL_TARGET_RES_BYTES
static uint32_t resident_bytes;
extern uint32_t img_memory_bound(const uint8_t *file, int size);
#endif
volatile uint32_t res_trace_tag;

static Entry *find(int id)
{
	int i;

	for (i = 0; i < SDL_TARGET_RES_CACHE; i++)
		if (cache[i].id == id + 1)
			return &cache[i];
	return 0;
}

static int missing_get(int id)
{
	return id >= 0 && id < RES_IDS && (missing[id >> 3] >> (id & 7)) & 1;
}

static void missing_set(int id)
{
	if (id >= 0 && id < RES_IDS)
		missing[id >> 3] |= (uint8_t)(1 << (id & 7));
}

#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
/* En HD las panoramicas (>16 MiB de texturas) no se traen por adelantado: se cargan al verse (D25). El prefetch
 * las marca aqui para no releer el fichero en cada linea; al dibujar se cargan igual que las demas. */
#define HD_PREFETCH_MAX (16u * 1024u * 1024u)
/* Tope de bytes de precarga sincrona por cuadro (T-1003): una linea que estrena varios sprites cargaba decenas de
 * MiB en el mismo cuadro (~50 cuadros >33 ms en ruta-1). Lo que no cabe se reintenta en el proximo prefetch; al
 * dibujar siempre se carga igual. Solo HD para no tocar el resto de consolas. */
#define HD_PREFETCH_SYNC_MAX (8u * 1024u * 1024u)
static uint32_t prefetch_used;
#ifndef SDL_TARGET_RES_BYTES
uint32_t img_memory_bound(const uint8_t *file, int size);
#endif
/* Sin img.c enlazado (pruebas unitarias de res.c) estos simbolos quedan en NULL y todo va sincrono; con img.c
 * mandan sus definiciones. Se comprueba cada puntero porque `weak` solo resuelve entre unidades de compilacion. */
extern int img_async_queue(const Image *owner, uint8_t *file, int n) __attribute__((weak));
extern int img_async_pending(const Image *img) __attribute__((weak));
extern uint32_t img_async_bound(const Image *img) __attribute__((weak));
extern int img_async_pending_any(void) __attribute__((weak));
extern const Image *img_async_pump(uint32_t *bound) __attribute__((weak));
extern int img_async_finish(const Image *img, uint32_t *bound) __attribute__((weak));
extern void img_async_discard(const Image *img) __attribute__((weak));

static uint8_t deferred[RES_IDS / 8];

static int deferred_get(int id)
{
	return id >= 0 && id < RES_IDS && (deferred[id >> 3] >> (id & 7)) & 1;
}

static void deferred_set(int id)
{
	if (id >= 0 && id < RES_IDS)
		deferred[id >> 3] |= (uint8_t)(1 << (id & 7));
}

static void deferred_clear(int id)
{
	if (id >= 0 && id < RES_IDS)
		deferred[id >> 3] &= (uint8_t)~(1 << (id & 7));
}

/* Marcadas por res_touch (conjunto `near` del lookahead: lo que se usa antes de la proxima linea). Una panoramica
 * diferida que entra en `near` se trae en ese prefetch: segundos antes de verse a ritmo real, no minutos. */
static uint8_t wanted[RES_IDS / 8];

static int wanted_get(int id)
{
	return id >= 0 && id < RES_IDS && (wanted[id >> 3] >> (id & 7)) & 1;
}

static void wanted_set(int id)
{
	if (id >= 0 && id < RES_IDS)
		wanted[id >> 3] |= (uint8_t)(1 << (id & 7));
}

static void wanted_clear(int id)
{
	if (id >= 0 && id < RES_IDS)
		wanted[id >> 3] &= (uint8_t)~(1 << (id & 7));
}
#endif

/* Desaloja la entrada menos usada que no pertenece a la escena actual. Con for_draw tambien puede desalojar una de
 * la escena actual que no se dibujo en este cuadro ni en el anterior (cuadros de animacion ya pasados o precargados).
 * Devuelve 0 si no hay ninguna. */
static int evict_one(int for_draw)
{
	int i, best = -1;

	for (i = 0; i < SDL_TARGET_RES_CACHE; i++)
		if (cache[i].id && !cache[i].snapshot_pinned && cache[i].last_use < scene_now &&
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
		    (!img_async_pending || !img_async_pending(&cache[i].image)) &&
#endif
		    (best < 0 || cache[i].last_use < cache[best].last_use))
			best = i;
	if (best < 0 && for_draw)
		for (i = 0; i < SDL_TARGET_RES_CACHE; i++)
			if (cache[i].id && !cache[i].snapshot_pinned && cache[i].last_draw + 1 < draw_clock &&
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
			    (!img_async_pending || !img_async_pending(&cache[i].image)) &&
#endif
			    (best < 0 || cache[i].last_draw < cache[best].last_draw))
				best = i;
	if (best < 0)
		return 0;
#if defined(VN_TRACE) || defined(VN_PSP_TEXTURE_DIAG)
	printf("res: evict id=%d scene=%lu slot=%u big=%u loaded=%u\n", cache[best].id - 1, (unsigned long)scene_now,
	       (unsigned)cache[best].image.vram_x, (unsigned)cache[best].image.big, (unsigned)cache[best].image.loaded);
#endif
	img_release(&cache[best].image);
#ifdef SDL_TARGET_RES_BYTES
	resident_bytes -= cache[best].bytes;
#endif
	cache[best].id = 0;
	return 1;
}

static Entry *new_entry(int for_draw)
{
	int i;

	for (;;) {
		for (i = 0; i < SDL_TARGET_RES_CACHE; i++)
			if (!cache[i].id)
				return &cache[i];
		if (!evict_one(for_draw))
			return 0;
	}
}

#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
/* Contabiliza una panoramica terminada por el bombeo (o por el fallback): como la carga sincrona. */
static void account_async(Entry *e, uint32_t bound)
{
	int id = e->id - 1;
	e->last_use = scene_now;
	e->last_draw = draw_clock;
#ifdef SDL_TARGET_RES_BYTES
	while (resident_bytes > SDL_TARGET_RES_BYTES - bound) {
		if (!evict_one(0))
			break;
	}
	e->bytes = bound;
	resident_bytes += bound;
#ifdef VN_TRACE
	printf("res: image=%d bound=%lu resident=%lu budget=%lu\n", id, (unsigned long)bound,
	       (unsigned long)resident_bytes, (unsigned long)SDL_TARGET_RES_BYTES);
#endif
#endif
	deferred_clear(id);
	wanted_clear(id);
}

/* Un fallo del bombeo elimina el SJob, pero deja su Image en cache sin cargar. Se invalida para que el
 * siguiente pedido pueda releer el archivo (y, si es dibujo, usar la carga sincronica). */
static int discard_failed_async(Entry *e)
{
	if (!img_async_pending || e->image.loaded || img_async_pending(&e->image))
		return 0;
	img_release(&e->image);
#ifdef SDL_TARGET_RES_BYTES
	resident_bytes -= e->bytes;
#endif
	e->bytes = 0;
	e->id = 0;
	return 1;
}
#endif

static const Image *load_image(int id, int for_draw)
{
	/* Estatico: 180 KB en el stack desbordan el del hilo principal de consolas como Wii (128 KB)
	 * y corrompen la memoria que sigue (crash en el primer SCENE). Cubre el disco de PS1 (su imagen mas grande
	 * mide 167 KB); un perfil con mas pixeles tiene imagenes mas grandes y se lee en el heap con el tamano real. */
	static uint8_t file[180000];
	uint8_t *buf = file;
	int cap = (int)sizeof(file);
	char path[32];
	Entry *e;
	int n, size;
#ifdef SDL_TARGET_RES_BYTES
	uint32_t required;
#endif
#ifdef VN_TRACE
	uint32_t rl_t0 = 0, rl_t1 = 0;
#endif

	e = find(id);
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	if (e && discard_failed_async(e))
		e = 0;
#endif
	if (e) {
		e->last_use = scene_now;
		if (for_draw)
			e->last_draw = draw_clock;
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
		/* Al dibujar una panoramica aun en curso se termina ya (fallback raro); si el bombeo fallo, se
		 * descarta y se recarga como siempre. Sin img.c enlazado no hay trabajo en curso. */
		if (for_draw && img_async_pending && img_async_pending(&e->image)) {
			uint32_t bound = 0, need = 0;
			/* El remate retiene crudo y textura a la vez (~2*bound) sobre lo residente: se hace sitio
			 * antes (T-1003), si no el pico suma los tres. Bloquea el hilo principal igual, pero sin
			 * desalojar lo que se esta dibujando. */
			if (img_async_bound)
				need = img_async_bound(&e->image);
#ifdef SDL_TARGET_RES_BYTES
			if (need && 2 * need < SDL_TARGET_RES_BYTES) {
				while (resident_bytes > SDL_TARGET_RES_BYTES - 2 * need) {
					if (!evict_one(0))
						break;
				}
				/* Y lo precargado que no se ha dibujado en los dos ultimos cuadros (T-1003). */
				while (resident_bytes > SDL_TARGET_RES_BYTES - 2 * need) {
					if (!evict_one(1))
						break;
				}
			}
#endif
			if (img_async_finish(&e->image, &bound) != 1) {
				img_async_discard(&e->image);
				e->id = 0;
				e = 0;
			} else {
				account_async(e, bound);
				return &e->image;
			}
		} else {
			return &e->image;
		}
#else
		return &e->image;
#endif
	}
	if (missing_get(id))
		return 0;
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* Diferida y todavia lejos (`near` no la toco): no releer el fichero hasta dibujarla. */
	if (!for_draw && deferred_get(id) && !wanted_get(id))
		return 0;
#endif
	snprintf(path, sizeof(path), "\\DATA\\I%04d.IMG", id);
	/* "No existe" y "no entra en mi buffer" no son lo mismo: marcar como ausente lo que solo era grande dejaba la
	 * imagen negra para siempre (paso con las 11 imagenes del perfil psp que pesaban mas de 180 KB). */
	if (cd_find(path, 0, &size) < 0) {
#ifdef VN_TRACE
		if (for_draw)
			printf("res: DRAW_MISS id=%d cause=file\n", id);
#endif
		missing_set(id);
		return 0;
	}
#ifdef VN_TRACE
	rl_t0 = SDL_GetTicks();
#endif
	if (size > cap) {
		if (size > RES_HEAP_MAX) {
			missing_set(id);
			return 0;
		}
		buf = malloc((size_t)size);
		if (!buf)
			return 0;
		cap = size;
	}
	n = cd_read_file(path, buf, cap);
	if (n < 0) {
		if (buf != file)
			free(buf);
		return 0;
	}
#ifdef VN_TRACE
	rl_t1 = SDL_GetTicks();
#endif
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* Una panoramica lejana no toca el presupuesto: se marca y se trae al dibujar (o al entrar en `near`).
	 * Decidirlo antes de desalojar evita expulsar texturas para un fichero que se descarta igual (T-979.1). */
	if (!for_draw && !wanted_get(id) && img_memory_bound(buf, n) > HD_PREFETCH_MAX) {
		deferred_set(id);
		if (buf != file)
			free(buf);
		return 0;
	}
#endif
#ifdef SDL_TARGET_RES_BYTES
	required = img_memory_bound(buf, n);
	if (required > SDL_TARGET_RES_BYTES) {
#ifdef VN_TRACE
		if (for_draw)
			printf("res: DRAW_MISS id=%d cause=image-budget\n", id);
#endif
		if (buf != file)
			free(buf);
		return 0;
	}
	while (resident_bytes > SDL_TARGET_RES_BYTES - required) {
		if (!evict_one(for_draw)) {
#ifdef SDL_TARGET_RES_SOFT_BYTES
			/* El presupuesto solo decide cuando desalojar: primero lo de la escena que ya no esta en pantalla
			 * (una escena larga cambia muchos sprites); si todo se esta dibujando, se carga igual. */
			if (evict_one(1))
				continue;
			break;
#endif
#ifdef VN_TRACE
			if (for_draw)
				printf("res: DRAW_MISS id=%d cause=bytes\n", id);
#endif
			if (buf != file)
				free(buf);
			return 0;
		}
	}
#endif
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* En `near` (wanted) la panoramica se encola en este prefetch: queda poco para verse. El presupuesto
	 * ya dejo sitio arriba. En exito el trabajo se queda con `buf` (no se libera); si la cola esta llena se
	 * difiere al proximo prefetch (T-1003) en vez de caerse a la carga sincrona que congela. */
	if (!for_draw && wanted_get(id) && img_memory_bound(buf, n) > HD_PREFETCH_MAX) {
		e = new_entry(for_draw);
		if (e) {
			memset(e, 0, sizeof(*e));
			e->id = id + 1;
			e->last_use = scene_now;
			e->last_draw = 0;
			/* La cola solo acepta buffer de heap (lo libera el trabajo al terminar); el estatico sigue sincrono. */
			if (buf != file && img_async_queue) {
				int qr = img_async_queue(&e->image, buf, n);
				if (qr == 0) {
#ifdef SDL_TARGET_RES_BYTES
					/* Reserva (T-1003): el bucle de arriba dejo sitio pero otros lo rellenan mientras el hilo
				 * decodifica; al completar, la textura nueva (bound) mas su crudo retenido (bound) mas lo
				 * residente picaba ~2*bound por encima. Se desaloja ya para que el pico no los sume. */
					while (resident_bytes > SDL_TARGET_RES_BYTES - required) {
						if (!evict_one(0))
							break;
					}
#endif
					return &e->image;
				}
				e->id = 0;
				free(buf);
				return 0;
			}
			e->id = 0;
			if (buf != file)
				free(buf);
			if (!img_async_queue) {
				deferred_set(id);
				wanted_clear(id);
			}
			return 0;
		}
	}
#endif
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT && defined(SDL_TARGET_RES_BYTES)
	/* La primera precarga del cuadro siempre pasa; el resto hasta 8 MiB (T-1003). */
	if (!for_draw && prefetch_used && prefetch_used + required > HD_PREFETCH_SYNC_MAX) {
		if (buf != file)
			free(buf);
		return 0;
	}
#endif
	e = new_entry(for_draw);
	if (!e) {
#ifdef VN_TRACE
		if (for_draw)
			printf("res: DRAW_MISS id=%d cause=slots\n", id);
#endif
		if (buf != file)
			free(buf);
		return 0;
	}
	memset(e, 0, sizeof(*e));
	e->id = id + 1;
	e->last_use = for_draw ? scene_now : scene_now + 1;
	e->last_draw = for_draw ? draw_clock : 0;
	if (img_load(&e->image, buf, n, 0, 0, 0)) {
#ifdef VN_TRACE
		if (for_draw)
			printf("res: DRAW_MISS id=%d cause=decode\n", id);
#endif
		e->id = 0;
		if (buf != file)
			free(buf);
		return 0;
	}
#ifdef VN_TRACE
	{
		uint32_t rl_t2 = SDL_GetTicks();

		printf("imgload: reloj=%u id=%d bytes=%d disco=%ums decod=%ums demanda=%d\n", draw_clock, id, n,
		       (unsigned)(rl_t1 - rl_t0), (unsigned)(rl_t2 - rl_t1), for_draw);
	}
#endif
#ifdef SDL_TARGET_RES_BYTES
	e->bytes = required;
	resident_bytes += required;
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	if (!for_draw)
		prefetch_used += required;
#endif
#if defined(__PSP__) && defined(VN_TRACE)
	{
		static size_t peak;
		static int invalid_reported;
		/* PPSSPP can return mallinfo values larger than the arena; reject those instead of claiming a false peak. */
		struct mallinfo memory = mallinfo();
		size_t vram_free = vmemavail(), vram_largest = vlargestblock();
		size_t sys_free = sceKernelTotalFreeMemSize(), sys_largest = sceKernelMaxFreeMemSize();
		if (memory.uordblks > memory.arena) {
			if (!invalid_reported) {
				invalid_reported = 1;
				printf("heap: mallinfo_invalid allocated=%lu arena=%lu\n",
				       (unsigned long)memory.uordblks, (unsigned long)memory.arena);
			}
		} else if (memory.uordblks > peak) {
			peak = memory.uordblks;
			printf("heap: peak_allocated=%lu arena=%lu free_chunks=%lu\n", (unsigned long)peak,
			       (unsigned long)memory.arena, (unsigned long)memory.fordblks);
		}
		printf("mem: event=image scene=%lu id=%d vram_free=%lu vram_largest=%lu sys_free=%lu sys_largest=%lu\n",
		       (unsigned long)scene_now, id, (unsigned long)vram_free, (unsigned long)vram_largest,
		       (unsigned long)sys_free, (unsigned long)sys_largest);
	}
#endif
#ifdef VN_TRACE
	printf("res: image=%d bound=%lu resident=%lu budget=%lu\n", id, (unsigned long)required,
	       (unsigned long)resident_bytes, (unsigned long)SDL_TARGET_RES_BYTES);
#endif
#endif
	if (buf != file)
		free(buf);
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	deferred_clear(id);
	wanted_clear(id);
#endif
	return &e->image;
}

#if !defined(SDL_TARGET_HD_PORT) || !SDL_TARGET_HD_PORT
#define PREFETCH_QUEUE     2048
#define PREFETCH_PER_FRAME 1
static uint16_t prefetch_queue[PREFETCH_QUEUE];
static int prefetch_head, prefetch_tail;
#endif

void res_new_scene(void)
{
	scene_now++;
#if !defined(SDL_TARGET_HD_PORT) || !SDL_TARGET_HD_PORT
	prefetch_head = prefetch_tail = 0;
#endif
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* La intencion de precarga es de la escena que la pidio: al cambiar, un capitulo cargado o saltado no debe
	 * traer antes de tiempo lo que marco (T-979.2). La linea que sigue vuelve a tocar su `near`. */
	memset(deferred, 0, sizeof(deferred));
	memset(wanted, 0, sizeof(wanted));
#endif
#if defined(__PSP__) && defined(VN_TRACE)
	printf("mem: event=scene scene=%lu vram_free=%lu vram_largest=%lu sys_free=%lu sys_largest=%lu\n",
	       (unsigned long)scene_now, (unsigned long)vmemavail(), (unsigned long)vlargestblock(),
	       (unsigned long)sceKernelTotalFreeMemSize(), (unsigned long)sceKernelMaxFreeMemSize());
#endif
}

#if !defined(SDL_TARGET_HD_PORT) || !SDL_TARGET_HD_PORT
/* Precarga acompasada (T-1135): res_prefetch encola y res_tick bombea una imagen por cuadro. Sin esto toda
 * la precarga de la linea entraba sincrona en un cuadro (tirones de 30-110 ms al avanzar dialogo en Vita,
 * segundos en PS2). Una por cuadro porque una sola decodificacion ya puede llenar el cuadro; la cola cubre
 * de sobra el lookahead (32/linea): nunca se descarta nada, entra el mismo conjunto que antes, solo repartido.
 * En HD sigue mandando su maquinaria asincrona. El dibujo (res_get) no pasa por la cola: lo que se necesita
 * ya, entra ya. Sin relojes: el presupuesto por conteo no necesita SDL y es determinista. */
static void prefetch_enqueue(int id)
{
	int i;

	if (id < 0 || id >= RES_IDS || (id & RES_SOUND) || missing_get(id) || find(id))
		return;
	for (i = prefetch_head; i != prefetch_tail; i = (i + 1) % PREFETCH_QUEUE)
		if (prefetch_queue[i] == id)
			return;
	if ((prefetch_tail + 1) % PREFETCH_QUEUE == prefetch_head)
		prefetch_head = (prefetch_head + 1) % PREFETCH_QUEUE;
	prefetch_queue[prefetch_tail] = (uint16_t)id;
	prefetch_tail = (prefetch_tail + 1) % PREFETCH_QUEUE;
}

static void pump_prefetch(void)
{
	int id;

	if (prefetch_head == prefetch_tail)
		return;
	id = prefetch_queue[prefetch_head];
	prefetch_head = (prefetch_head + 1) % PREFETCH_QUEUE;
	if (!find(id))
		load_image(id, 0);
}
#endif

void res_tick(void)
{
	draw_clock++;
#if !defined(SDL_TARGET_HD_PORT) || !SDL_TARGET_HD_PORT
	pump_prefetch();
#endif
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	int i;
	prefetch_used = 0;
	/* Las llamadas del nuevo scene ya hicieron res_touch: solo se cancelan trabajos que quedaron fuera. */
	for (i = 0; i < SDL_TARGET_RES_CACHE; i++) {
		Entry *e = &cache[i];
		if (e->id && e->last_use < scene_now && img_async_pending && img_async_pending(&e->image)) {
			if (img_async_discard)
				img_async_discard(&e->image);
			img_release(&e->image);
#ifdef SDL_TARGET_RES_BYTES
			resident_bytes -= e->bytes;
#endif
			e->bytes = 0;
			e->id = 0;
		}
	}
	/* Bombeo de panoramicas (<=8 ms por cuadro); al completar se contabilizan como una carga mas. */
	if (img_async_pending_any && img_async_pending_any()) {
		const Image *done;
		uint32_t bound = 0;
		while ((done = img_async_pump(&bound)) != NULL) {
			for (i = 0; i < SDL_TARGET_RES_CACHE; i++)
				if (cache[i].id && &cache[i].image == done)
					break;
			if (i < SDL_TARGET_RES_CACHE)
				account_async(&cache[i], bound);
		}
	}
	for (i = 0; i < SDL_TARGET_RES_CACHE; i++)
		if (cache[i].id)
			discard_failed_async(&cache[i]);
#endif
}

const Image *res_get(int id)
{
	return load_image(id, 1);
}

void res_touch(int id)
{
	Entry *e = find(id);

	if (e)
		e->last_use = scene_now;
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	else if (!(deferred_get(id) && !img_async_queue))
		wanted_set(id);
#endif
}

void res_preload(int id)
{
#if !defined(SDL_TARGET_HD_PORT) || !SDL_TARGET_HD_PORT
	prefetch_enqueue(id);
#else
	load_image(id, 0);
#endif
}

const Image *res_peek(int id)
{
	Entry *e = find(id);

	return e ? &e->image : 0;
}

int res_reserve_snapshot(int *x, int *y)
{
	if (x)
		*x = 0;
	if (y)
		*y = 0;
	return 1;
}

void res_release_snapshot(void)
{
}

void res_snapshot_pin(int texture_slot, int pinned)
{
	int i;
	if (texture_slot <= 0)
		return;
	for (i = 0; i < SDL_TARGET_RES_CACHE; i++)
		if (cache[i].id && cache[i].image.loaded && cache[i].image.vram_x == texture_slot)
			cache[i].snapshot_pinned = (uint8_t)(pinned != 0);
}

void res_prefetch(const uint16_t *ids, int n)
{
	int i;
	/* RES_SOUND: look_ahead mezcla sonidos ambientales con las imagenes (en PS1 van a la cache de RAM); aqui el
	 * audio los lee solo al sonar. Tratarlos como imagen buscaba I32770.IMG y demas en cada vistazo. */
	for (i = 0; i < n; i++)
		if (!(ids[i] & RES_SOUND))
			res_preload(ids[i]);
}

int res_prefetch_busy(void)
{
	return 0;
}

int res_have(int id)
{
	/* un sonido no espera a esta cache: con 0 el motor volvia a pedir toda la precarga en cada linea */
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* diferida y todavia lejos: ya se vio que es panoramica; no releerla hasta dibujarla (o hasta que entre
	 * en `near`, que res_touch marca como wanted y res_have deja pasar como ausente para forzar el prefetch) */
	if (!(id & RES_SOUND) && deferred_get(id) && !wanted_get(id))
		return 1;
#endif
	return (id & RES_SOUND) || res_peek(id) != NULL;
}

const uint8_t *res_cached_file(int id, int *n)
{
	(void)id;
	if (n)
		*n = 0;
	return NULL;
}

uint8_t *res_borrow_cache(int *n)
{
	if (n)
		*n = 0;
	return NULL;
}
