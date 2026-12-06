#include "audio_native.h"
#ifdef VN_NATIVE_AUDIO
#include "audio.h"
#include "sdl_target.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_EE)
#include "vorbis_stb.h"
/* Los archivos de audio (PCM y el indice) tampoco quedan abiertos: van por PS2Stream (vease vorbis_stb.c). */
#define FILE              PS2Stream
#define fopen(path, mode) ps2_stream_open(path)
#define fread             ps2_stream_read
#define fseek             ps2_stream_seek
#define ftell             ps2_stream_tell
#define fclose            ps2_stream_close
#else
#include <vorbis/vorbisfile.h>
#endif

#define RATE     44100
#define PCM_RATE 22050
#if SDL_TARGET_PCM_STEREO
/* PS4/PS5 (perfiles ps4/ps5, T-861): efectos/UI en PCM estereo a 44.1 kHz. El resto de consolas usa
 * PCM mono a 22050 Hz y duplica cada muestra al mezclar para subirlo a 44100 Hz. */
#define PCM_CHANNELS 2
#else
#define PCM_CHANNELS 1
#endif
#define VOICES        15
#define MUSIC_A       0
#define AMBIENT_A     2
#define SFX_A         6
#define UI_VOICE      14
#define BUFFER_FRAMES 1024
/* Multiplo de 64 y <= 4096 (requisito de sceAudio en PSP/Vita; ~46,4 ms @ 44.1 kHz). */
#define SDL_AUDIO_SAMPLES 2048
#if defined(__PSP__) || defined(_EE)
/* PSP-1000 (24 MiB utiles) y PS2 (32 MiB RAM): 15 * 16384 * 4 = 960 KiB (~372 ms @ 44.1 kHz). */
#define RING_FRAMES 16384
#else
/* Vita (512 MiB) y demas consolas: 15 * 32768 * 4 = 1920 KiB (~743 ms @ 44.1 kHz). */
#define RING_FRAMES 32768
#endif

typedef struct {
	int value, target, step, remainder, error, duration, left, sign;
} Gain;
typedef struct {
	OggVorbis_File file;
	FILE *pcm_file;
	int open, id, loop, pos, count, channel, paused;
	volatile int finished;
	volatile int decode_done;
	int pcm_format;
	int pcm_phase, pcm_sample;
	int ring_read, ring_write, ring_count;
	int16_t samples[BUFFER_FRAMES * 2];
	Gain gain;
	const int16_t *clip;
	int clip_frames;
} Stream;
typedef struct {
	int16_t *samples;
	int frames;
} UiClip;
static UiClip ui_clips[2];
static Stream voices[VOICES];
static int16_t audio_ring[VOICES][RING_FRAMES * 2];
static Gain buses[6];
static Gain level_gain[2];
static SDL_AudioDeviceID device;
static SDL_mutex *decode_mutex, *ring_mutex;
static SDL_sem *decode_sem;
static SDL_Thread *decode_thread;
static volatile int decode_running;
static uint8_t loops[256];
static uint8_t pcm_ids[256];
static int entry_count, title_id, click_id, back_id;
static int current = -1, queued = -1, next_sfx;
static int music_level = 10, sfx_level = 10;
#ifdef VN_TRACE
static Uint32 mix_calls, mix_frames, mix_ms, mix_max_ms, mix_late;
static int mix_raw_peak, mix_gain_peak, mix_bus_peak;
static Uint32 mix_clipped;
static Uint32 mix_underruns, mix_underrun_calls;
static int mix_ring_min = RING_FRAMES;
static int mix_last_ur_voice = -1, mix_last_ur_id = -1, mix_last_ur_avail = -1;
static Uint32 mix_last_ur_time;
static Uint32 decode_ms, decode_blocks,
    decode_max_ms; /* tiempo del hilo de decodificacion, lectura de disco incluida */
#endif
static volatile int decode_busy; /* el hilo de decodificacion tiene decode_mutex (vease audio_update) */
static volatile int opening_slot = -1;
#if defined(_EE)
typedef struct {
	int active;
	int cancel;
	int id;
	int loop;
	int channel;
	int fade;
	int is_music;
	int is_queue;
	int old_slot;
	ogg_int64_t seek_pos;
} OpenReq;
static OpenReq open_reqs[VOICES];
#endif
extern const char *cd_root(void);

#if SDL_TARGET_PCM_STEREO || SDL_TARGET_HD_PORT
/* Archivos PCM y ov_read(..., bigendianp=0, word=2, sgned=1) producen bytes S16LE. PS3 (PowerPC big-endian) no
 * puede alimentar el dispositivo con bytes LE; convertir al entrar: anillo, clips UI, volumen y fundidos siempre
 * usan valores nativos. En LE la conversion se compila vacia. */
static void decode_s16le(int16_t *samples, int count)
{
#if SDL_BYTEORDER == SDL_BIG_ENDIAN
	int i;

	for (i = 0; i < count; i++)
		samples[i] = (int16_t)SDL_Swap16((uint16_t)samples[i]);
#else
	(void)samples;
	(void)count;
#endif
}
#endif

static void gain_set(Gain *gain, int target, int tenths)
{
	int delta = target - gain->value;
	memset(gain, 0, sizeof(*gain));
	gain->target = target;
	gain->value = target - delta;
	gain->duration = gain->left = tenths * (RATE / 10);
	if (gain->duration <= 0) {
		gain->value = target;
		gain->left = 0;
		return;
	}
	gain->step = delta / gain->duration;
	gain->sign = delta < 0 ? -1 : 1;
	gain->remainder = (delta < 0 ? -delta : delta) % gain->duration;
}

static int gain_next(Gain *gain)
{
	if (gain->left > 0) {
		gain->value += gain->step;
		gain->error += gain->remainder;
		if (gain->error >= gain->duration) {
			gain->value += gain->sign;
			gain->error -= gain->duration;
		}
		if (--gain->left == 0)
			gain->value = gain->target;
	}
	return gain->value;
}

static void close_stream(Stream *voice)
{
#ifdef VN_PSP_AUDIO_DIAG
	if (voice->open && !voice->pcm_file)
		printf("audio: closing vorbis id=%d voice=%p pos=%d count=%d\n", voice->id, (void *)voice, voice->pos,
		       voice->count);
#endif
	if (voice->pcm_file)
		fclose(voice->pcm_file);
	else if (voice->open)
		ov_clear(&voice->file);
	memset(voice, 0, sizeof(*voice));
	voice->id = -1;
}

static int open_stream(Stream *voice, int id, int loop, int channel)
{
	char path[640];
	vorbis_info *info;
	long bytes;
	int paused = voice->paused;
#ifdef VN_TRACE
	Uint32 open_began = SDL_GetTicks();
#endif
	close_stream(voice);
	voice->paused = paused;
#ifdef VN_PSP_AUDIO_DIAG
	printf("audio: opening id=%d voice=%p loop=%d channel=%d\n", id, (void *)voice, loop, channel);
#endif
	if (id < 0 || id >= entry_count)
		return 0;
	if (pcm_ids[id]) {
		snprintf(path, sizeof(path), "%s/A%04d.PCM", cd_root(), id);
		voice->pcm_file = fopen(path, "rb");
		if (!voice->pcm_file) {
			printf("audio: cannot open %s\n", path);
			return 0;
		}
		voice->open = 1;
		voice->pcm_format = 1;
		voice->id = id;
		voice->loop = loop;
		voice->channel = channel;
		voice->gain.value = voice->gain.target = 65536;
#if SDL_TARGET_PCM_STEREO
		bytes = (long)fread(voice->samples, sizeof(int16_t) * PCM_CHANNELS, BUFFER_FRAMES, voice->pcm_file);
		decode_s16le(voice->samples, (int)bytes * PCM_CHANNELS);
#else
		bytes = (long)fread(voice->samples, sizeof(int16_t), BUFFER_FRAMES, voice->pcm_file);
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
		decode_s16le(voice->samples, (int)bytes);
#endif
#endif
		voice->count = (int)bytes;
		if (!voice->count) {
			close_stream(voice);
			return 0;
		}
#ifdef VN_TRACE
		printf("audio: PCM id=%d loop=%d channel=%d\n", id, loop, channel);
#endif
		return 1;
	}
	snprintf(path, sizeof(path), "%s/A%04d.OGG", cd_root(), id);
	if (ov_fopen(path, &voice->file) != 0) {
		printf("audio: cannot open %s\n", path);
		return 0;
	}
	voice->open = 1;
	info = ov_info(&voice->file, -1);
	if (!info || info->rate != RATE || info->channels != 2) {
		printf("audio: expected 44100 Hz stereo: %s\n", path);
		close_stream(voice);
		return 0;
	}
	voice->id = id;
	voice->loop = loop;
	voice->channel = channel;
	voice->gain.value = voice->gain.target = 65536;
	/* Vorbis builds its decode tables on the first read. Do that before playback. */
	{
		int section;
		long bytes = ov_read(&voice->file, (char *)voice->samples, sizeof(voice->samples), 0, 2, 1, &section);
		if (bytes <= 0) {
			close_stream(voice);
			return 0;
		}
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
		decode_s16le(voice->samples, (int)bytes / 2);
#endif
		voice->count = (int)bytes / 4;
	}
#ifdef VN_TRACE
	printf("audio: OGG id=%d loop=%d channel=%d open_ms=%lu\n", id, loop, channel,
	       (unsigned long)(SDL_GetTicks() - open_began));
#endif
	return 1;
}

static int read_frame(Stream *voice, int *left, int *right)
{
	int tries = 0;
	if (voice->clip && !voice->finished) {
		if (voice->pos >= voice->clip_frames) {
			voice->finished = 1;
			return 0;
		}
		*left = voice->clip[voice->pos * 2];
		*right = voice->clip[voice->pos * 2 + 1];
		voice->pos++;
		return 1;
	}
	if (!voice->open || voice->finished || voice->decode_done)
		return 0;
	if (voice->pcm_format) {
#if SDL_TARGET_PCM_STEREO
		/* PCM estereo a 44100 Hz: un cuadro por par L/R, sin duplicar ni remuestrear. */
		while (voice->pos >= voice->count) {
			size_t frames =
			    fread(voice->samples, sizeof(int16_t) * PCM_CHANNELS, BUFFER_FRAMES, voice->pcm_file);
			if (frames) {
				decode_s16le(voice->samples, (int)frames * PCM_CHANNELS);
				voice->pos = 0;
				voice->count = (int)frames;
				break;
			}
			if (++tries <= 8 && voice->loop && fseek(voice->pcm_file, 0, SEEK_SET) == 0)
				continue;
			voice->decode_done = 1;
			return 0;
		}
		*left = voice->samples[voice->pos * 2];
		*right = voice->samples[voice->pos * 2 + 1];
		voice->pos++;
		return 1;
#else
		if (voice->pcm_phase) {
			voice->pcm_phase = 0;
			*left = *right = voice->pcm_sample;
			return 1;
		}
		while (voice->pos >= voice->count) {
			size_t frames = fread(voice->samples, sizeof(int16_t), BUFFER_FRAMES, voice->pcm_file);
			if (frames) {
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
				decode_s16le(voice->samples, (int)frames);
#endif
				voice->pos = 0;
				voice->count = (int)frames;
				break;
			}
			if (++tries <= 8 && voice->loop && fseek(voice->pcm_file, 0, SEEK_SET) == 0)
				continue;
			voice->decode_done = 1;
			return 0;
		}
		voice->pcm_sample = voice->samples[voice->pos++];
		voice->pcm_phase = 1;
		*left = *right = voice->pcm_sample;
		return 1;
#endif
	}
	while (voice->pos >= voice->count) {
		long bytes;
		int section;
		bytes = ov_read(&voice->file, (char *)voice->samples, sizeof(voice->samples), 0, 2, 1, &section);
		if (bytes > 0) {
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
			decode_s16le(voice->samples, (int)bytes / 2);
#endif
			voice->pos = 0;
			voice->count = (int)bytes / 4;
			break;
		}
		if (++tries > 8 || (bytes == 0 && (!voice->loop || ov_pcm_seek(&voice->file, 0) != 0))) {
			voice->decode_done = 1;
			return 0;
		}
	}
	*left = voice->samples[voice->pos * 2];
	*right = voice->samples[voice->pos * 2 + 1];
	voice->pos++;
	return 1;
}

/* El hilo de audio solo consume PCM ya decodificado. Vorbis y la lectura de la Memory Stick corren fuera del
 * callback, que en PPSSPP/PSP debe devolver 2048 cuadros cada ~46 ms. */
static void ring_write_frames(int slot, const int16_t *samples, int frames)
{
	Stream *voice = &voices[slot];
	int i;
	if (frames <= 0)
		return;
	SDL_LockMutex(ring_mutex);
	for (i = 0; i < frames && voice->ring_count < RING_FRAMES; i++) {
		int at = voice->ring_write * 2;
		audio_ring[slot][at] = samples[i * 2];
		audio_ring[slot][at + 1] = samples[i * 2 + 1];
		voice->ring_write = (voice->ring_write + 1) % RING_FRAMES;
		voice->ring_count++;
	}
	SDL_UnlockMutex(ring_mutex);
}

static void prime_stream(int slot);

static int SDLCALL decode_worker(void *userdata)
{
#if defined(SDL_TARGET_HD_PORT) && SDL_TARGET_HD_PORT
	/* La pila fija de 16 KB del hilo en PSL1GHT no alcanza para el bloque junto a ov_read (T-809). */
	static int16_t block[BUFFER_FRAMES * 2];
#else
	int16_t block[BUFFER_FRAMES * 2];
#endif
	int running = 1;
	int turn_blocks = 0;
	(void)userdata;
#if defined(_EE)
	/* TIME_CRITICAL para decodificar sin underruns en PS2. */
	SDL_SetThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL);
#elif defined(__PSP__)
	/* SDL_SetThreadPriority no cambia la prioridad en PSP: user_main corre en 32 (cooperativo). 24 < 32 adelanta
	 * al hilo principal cuando el anillo necesita datos y cede con SDL_Delay(2) al llenarlo. */
	sceKernelChangeThreadPriority(0, 24);
#else
	/* En Vita debe poder adelantar al hilo principal cuando carga imagenes o lee disco. */
	SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH);
#endif
	while (running) {
		int i, best = -1, best_avail = RING_FRAMES + 1;
		int n = 0, l, r;
#if defined(_EE)
		int open_slot = -1;
		OpenReq req;
		SDL_LockMutex(ring_mutex);
		for (i = 0; i < UI_VOICE; i++) {
			if (open_reqs[i].active) {
				open_slot = i;
				req = open_reqs[i];
				open_reqs[i].active = 0;
				open_reqs[i].cancel = 0;
				opening_slot = i;
				break;
			}
		}
		SDL_UnlockMutex(ring_mutex);
		if (open_slot >= 0) {
			int ok;
			SDL_LockMutex(decode_mutex);
			decode_busy = 1;
			close_stream(&voices[open_slot]);
			voices[open_slot].paused = 1;
			decode_busy = 0;
			SDL_UnlockMutex(decode_mutex);
			ok = open_stream(&voices[open_slot], req.id, req.loop, req.channel);
			if (ok) {
				if (req.seek_pos > 0) {
					ogg_int64_t total = ov_pcm_total(&voices[open_slot].file, -1);
					if (total > 0) {
						ov_pcm_seek(&voices[open_slot].file, req.seek_pos % total);
						voices[open_slot].pos = voices[open_slot].count = 0;
					}
				}
				prime_stream(open_slot);
			}
			SDL_LockMutex(decode_mutex);
			SDL_LockAudioDevice(device);
			SDL_LockMutex(ring_mutex);
			if (open_reqs[open_slot].active || open_reqs[open_slot].cancel) {
				if (ok)
					close_stream(&voices[open_slot]);
				open_reqs[open_slot].cancel = 0;
			} else if (ok) {
				if (req.fade > 0) {
					voices[open_slot].gain.value = 0;
					gain_set(&voices[open_slot].gain, 65536, req.fade);
				}
				if (req.is_queue) {
					if (current >= 0)
						queued = open_slot;
					else {
						voices[open_slot].paused = 0;
						current = open_slot;
					}
				} else {
					voices[open_slot].paused = 0;
					if (req.is_music && req.old_slot >= 0 && req.old_slot != open_slot &&
					    req.fade <= 0)
						close_stream(&voices[req.old_slot]);
				}
			}
			opening_slot = -1;
			SDL_UnlockMutex(ring_mutex);
			SDL_UnlockAudioDevice(device);
			SDL_UnlockMutex(decode_mutex);
			continue;
		}
#endif
		SDL_LockMutex(decode_mutex);
		decode_busy = 1;
		SDL_LockMutex(ring_mutex);
		for (i = 0; i < UI_VOICE; i++) {
			Stream *voice = &voices[i];
			if (i != opening_slot && voice->open && !voice->clip && !voice->finished &&
			    !voice->decode_done && voice->ring_count <= RING_FRAMES - BUFFER_FRAMES &&
			    voice->ring_count < best_avail) {
				best = i;
				best_avail = voice->ring_count;
			}
		}
		SDL_UnlockMutex(ring_mutex);
		if (best >= 0) {
			Stream *voice = &voices[best];
#ifdef VN_TRACE
			Uint32 decode_began = SDL_GetTicks();
			Uint32 block_ms;
#endif
			while (n < BUFFER_FRAMES && read_frame(voice, &l, &r)) {
				block[n * 2] = (int16_t)l;
				block[n * 2 + 1] = (int16_t)r;
				n++;
			}
#ifdef VN_TRACE
			block_ms = SDL_GetTicks() - decode_began;
			decode_ms += block_ms;
			decode_blocks++;
			if (block_ms > decode_max_ms)
				decode_max_ms = block_ms;
#endif
			if (n)
				ring_write_frames(best, block, n);
			turn_blocks++;
		}
		running = decode_running;
		decode_busy = 0;
		SDL_UnlockMutex(decode_mutex);
		if (running && (best < 0 || (best_avail >= 6144 && turn_blocks >= 2))) {
			if (decode_sem) {
				SDL_SemWaitTimeout(decode_sem, 100);
				while (SDL_SemTryWait(decode_sem) == 0) {
				}
			} else {
				SDL_Delay(2);
			}
			turn_blocks = 0;
		}
	}
	return 0;
}

static void prime_stream(int slot)
{
	Stream *voice = &voices[slot];
	int16_t block[BUFFER_FRAMES * 2];
	int n, l, r, blocks = 4;
	/* Prellenar 4096 cuadros (~93 ms = 2 callbacks SDL de 2048) antes de soltar la voz. */
	while (blocks--) {
		n = 0;
		while (n < BUFFER_FRAMES && read_frame(voice, &l, &r)) {
			block[n * 2] = (int16_t)l;
			block[n * 2 + 1] = (int16_t)r;
			n++;
		}
		if (n > 0)
			ring_write_frames(slot, block, n);
		if (n < BUFFER_FRAMES)
			break;
	}
	if (decode_sem)
		SDL_SemPost(decode_sem);
}

static int mix_samples(int32_t *dst, const int16_t *src, int n, Stream *voice, int bus_vol, int level)
{
	int f;

	if (n <= 0)
		return 0;
	if (!voice->gain.left) {
		int gain = voice->gain.value;
		if (voice->gain.target == 0)
			n = 1;
#ifdef VN_TRACE
		if (gain > mix_gain_peak)
			mix_gain_peak = gain;
		if (bus_vol > mix_bus_peak)
			mix_bus_peak = bus_vol;
#endif
		if (gain == 65536 && bus_vol == 255 && level == 65536) {
			for (f = 0; f < n; f++) {
				int l = src[f * 2];
				int r = src[f * 2 + 1];
#ifdef VN_TRACE
				if (l > mix_raw_peak || -l > mix_raw_peak)
					mix_raw_peak = l < 0 ? -l : l;
#endif
				dst[f * 2] += l;
				dst[f * 2 + 1] += r;
			}
		} else {
			for (f = 0; f < n; f++) {
				int l = src[f * 2];
				int r = src[f * 2 + 1];
#ifdef VN_TRACE
				if (l > mix_raw_peak || -l > mix_raw_peak)
					mix_raw_peak = l < 0 ? -l : l;
#endif
				l = (l * gain >> 16) * bus_vol / 255;
				r = (r * gain >> 16) * bus_vol / 255;
				dst[f * 2] += l * level >> 16;
				dst[f * 2 + 1] += r * level >> 16;
			}
		}
		if (voice->gain.target == 0)
			voice->finished = 1;
		return n;
	}
	for (f = 0; f < n; f++) {
		int l = src[f * 2];
		int r = src[f * 2 + 1];
		int gain = gain_next(&voice->gain);
#ifdef VN_TRACE
		if (l > mix_raw_peak || -l > mix_raw_peak)
			mix_raw_peak = l < 0 ? -l : l;
		if (gain > mix_gain_peak)
			mix_gain_peak = gain;
		if (bus_vol > mix_bus_peak)
			mix_bus_peak = bus_vol;
#endif
		l = (l * gain >> 16) * bus_vol / 255;
		r = (r * gain >> 16) * bus_vol / 255;
		dst[f * 2] += l * level >> 16;
		dst[f * 2 + 1] += r * level >> 16;
		if (!voice->gain.left && voice->gain.target == 0) {
			voice->finished = 1;
			return f + 1;
		}
	}
	return n;
}

static void mix(void *userdata, Uint8 *data, int bytes)
{
#ifdef VN_TRACE
	Uint32 begin = SDL_GetTicks();
	int had_underrun = 0;
#endif
	static int32_t mix_buf[SDL_AUDIO_SAMPLES * 2];
	int16_t *out = (int16_t *)data;
	int frame, i, starts[VOICES], available[VOICES], consumed[VOICES] = {0};
	int frames = bytes / 4;
	int fast_path = queued < 0 && frames <= SDL_AUDIO_SAMPLES && !level_gain[0].left && !level_gain[1].left;
	(void)userdata;
#if defined(__PSP__)
	{
		static int audio_prio_set;
		if (!audio_prio_set) {
			audio_prio_set = 1;
			sceKernelChangeThreadPriority(0, 20);
		}
	}
#endif
	SDL_LockMutex(ring_mutex);
	for (i = 0; i < VOICES; i++) {
		starts[i] = voices[i].ring_read;
		available[i] = voices[i].ring_count;
	}
	SDL_UnlockMutex(ring_mutex);
#ifdef VN_TRACE
	for (i = 0; i < VOICES; i++) {
		Stream *voice = &voices[i];
		if (voice->open && !voice->paused && !voice->finished && !voice->clip && !voice->decode_done &&
		    available[i] < mix_ring_min)
			mix_ring_min = available[i];
	}
#endif
	for (i = 0; i < 6 && fast_path; i++) {
		if (buses[i].left)
			fast_path = 0;
	}
	if (fast_path) {
		int music_gain = level_gain[0].value;
		int sfx_gain = level_gain[1].value;
		memset(mix_buf, 0, (size_t)frames * 2 * sizeof(int32_t));
		for (i = 0; i < VOICES; i++) {
			Stream *voice = &voices[i];
			int bus_vol, level;
			if (voice->paused || voice->finished)
				continue;
			bus_vol = buses[voice->channel].value;
			level = voice->channel == 0 ? music_gain : sfx_gain;
			if (voice->clip) {
				int avail = voice->clip_frames - voice->pos;
				int n = avail < frames ? avail : frames;
				int used = mix_samples(mix_buf, &voice->clip[voice->pos * 2], n, voice, bus_vol, level);
				voice->pos += used;
				if (avail < frames)
					voice->finished = 1;
			} else if (voice->open) {
				int n = available[i] < frames ? available[i] : frames;
				int first = RING_FRAMES - starts[i];
				int used;
				if (first > n)
					first = n;
				used =
				    mix_samples(mix_buf, &audio_ring[i][starts[i] * 2], first, voice, bus_vol, level);
				if (used == first && n > first && !voice->finished)
					used += mix_samples(&mix_buf[first * 2], &audio_ring[i][0], n - first, voice,
					                    bus_vol, level);
				consumed[i] = used;
				if (n < frames && !voice->finished) {
					if (voice->decode_done)
						voice->finished = 1;
					else {
#ifdef VN_TRACE
						mix_underruns += (Uint32)(frames - n);
						if (!had_underrun) {
							mix_last_ur_voice = i;
							mix_last_ur_id = voice->id;
							mix_last_ur_avail = available[i];
							mix_last_ur_time = begin;
						}
						had_underrun = 1;
#endif
					}
				}
			}
		}
		for (frame = 0; frame < frames * 2; frame++) {
			int32_t s = mix_buf[frame];
#ifdef VN_TRACE
			if ((frame & 1) == 0 && (s < -32768 || s > 32767))
				mix_clipped++;
#endif
			out[frame] = (int16_t)(s < -32768 ? -32768 : s > 32767 ? 32767 : s);
		}
	} else {
		for (frame = 0; frame < frames; frame++) {
			int left = 0, right = 0, volume[6];
			int music_gain = gain_next(&level_gain[0]);
			int sfx_gain = gain_next(&level_gain[1]);
			for (i = 0; i < 6; i++)
				volume[i] = gain_next(&buses[i]);
			for (i = 0; i < VOICES; i++) {
				Stream *voice = &voices[i];
				int l = 0, r = 0, gain, level, have_sample = 0;
				if (voice->paused || voice->finished)
					continue;
				if (voice->clip) {
					if (voice->pos < voice->clip_frames) {
						l = voice->clip[voice->pos * 2];
						r = voice->clip[voice->pos * 2 + 1];
						voice->pos++;
						have_sample = 1;
					} else
						voice->finished = 1;
				} else if (voice->open && consumed[i] < available[i]) {
					int at = ((starts[i] + consumed[i]) % RING_FRAMES) * 2;
					l = audio_ring[i][at];
					r = audio_ring[i][at + 1];
					consumed[i]++;
					have_sample = 1;
				} else if (voice->open && voice->decode_done && consumed[i] >= available[i]) {
					if (i == current && queued >= 0) {
						voices[queued].paused = 0;
						current = queued;
						queued = -1;
					} else
						voice->finished = 1;
				} else if (voice->open) {
#ifdef VN_TRACE
					mix_underruns++;
					if (!had_underrun) {
						mix_last_ur_voice = i;
						mix_last_ur_id = voice->id;
						mix_last_ur_avail = available[i];
						mix_last_ur_time = begin;
					}
					had_underrun = 1;
#endif
				}
				if (!have_sample)
					continue;
				gain = gain_next(&voice->gain);
				level = voice->channel == 0 ? music_gain : sfx_gain;
#ifdef VN_TRACE
				if (l > mix_raw_peak || -l > mix_raw_peak)
					mix_raw_peak = l < 0 ? -l : l;
				if (gain > mix_gain_peak)
					mix_gain_peak = gain;
				if (volume[voice->channel] > mix_bus_peak)
					mix_bus_peak = volume[voice->channel];
#endif
				l = (l * gain >> 16) * volume[voice->channel] / 255;
				r = (r * gain >> 16) * volume[voice->channel] / 255;
				left += l * level >> 16;
				right += r * level >> 16;
				if (!voice->gain.left && voice->gain.target == 0)
					voice->finished = 1;
			}
			out[frame * 2] = (int16_t)(left < -32768 ? -32768 : left > 32767 ? 32767 : left);
			out[frame * 2 + 1] = (int16_t)(right < -32768 ? -32768 : right > 32767 ? 32767 : right);
#ifdef VN_TRACE
			mix_clipped += left < -32768 || left > 32767;
#endif
		}
	}
	int need_decode = 0;
	SDL_LockMutex(ring_mutex);
	for (i = 0; i < VOICES; i++) {
		if (consumed[i] > 0) {
			voices[i].ring_read = (voices[i].ring_read + consumed[i]) % RING_FRAMES;
			voices[i].ring_count -= consumed[i];
		}
		if (voices[i].open && !voices[i].clip && !voices[i].finished && !voices[i].decode_done &&
		    voices[i].ring_count <= RING_FRAMES - BUFFER_FRAMES)
			need_decode = 1;
	}
	SDL_UnlockMutex(ring_mutex);
	if (need_decode && decode_sem)
		SDL_SemPost(decode_sem);
#ifdef VN_TRACE
	{
		Uint32 elapsed = SDL_GetTicks() - begin;
		mix_calls++;
		mix_frames += bytes / 4;
		mix_ms += elapsed;
		if (elapsed > mix_max_ms)
			mix_max_ms = elapsed;
		if (elapsed * RATE > (Uint32)(bytes / 4) * 1000)
			mix_late++;
		if (had_underrun)
			mix_underrun_calls++;
	}
#endif
}

static int load_ui_clip(UiClip *clip, int id)
{
	Stream source;
	int l, r, frames = 0;
	ogg_int64_t total;
	memset(&source, 0, sizeof(source));
	if (!open_stream(&source, id, 0, AUDIO_CH_SFX))
		return 0;
	/* UI assets are short; bound decoded storage to one second per clip. */
	if (source.pcm_format) {
		if (fseek(source.pcm_file, 0, SEEK_END) != 0) {
			close_stream(&source);
			return 0;
		}
#if SDL_TARGET_PCM_STEREO
		total = ftell(source.pcm_file) / (ogg_int64_t)(sizeof(int16_t) * PCM_CHANNELS);
		if (fseek(source.pcm_file, source.count * (long)(sizeof(int16_t) * PCM_CHANNELS), SEEK_SET) != 0) {
			close_stream(&source);
			return 0;
		}
#else
		total = (ftell(source.pcm_file) / (ogg_int64_t)sizeof(int16_t)) * (RATE / PCM_RATE);
		if (fseek(source.pcm_file, source.count * (long)sizeof(int16_t), SEEK_SET) != 0) {
			close_stream(&source);
			return 0;
		}
#endif
	} else {
		total = ov_pcm_total(&source.file, -1);
	}
	if (total <= 0 || total > RATE) {
		close_stream(&source);
		return 0;
	}
	clip->samples = malloc((size_t)total * 4);
	if (!clip->samples) {
		close_stream(&source);
		return 0;
	}
	while (frames < (int)total && read_frame(&source, &l, &r)) {
		clip->samples[frames * 2] = (int16_t)l;
		clip->samples[frames * 2 + 1] = (int16_t)r;
		frames++;
	}
	close_stream(&source);
	if (frames != (int)total) {
		free(clip->samples);
		clip->samples = NULL;
		return 0;
	}
	clip->frames = frames;
	return 1;
}

#if SDL_TARGET_PCM_STEREO || SDL_TARGET_HD_PORT
static int audio_init_failed(void)
{
	for (int i = 0; i < 2; i++) {
		free(ui_clips[i].samples);
		memset(&ui_clips[i], 0, sizeof(ui_clips[i]));
	}
	return -1;
}
#endif

int audio_init(void)
{
	char path[640];
	uint8_t header[12];
	FILE *file;
	SDL_AudioSpec spec;
	int i;
	snprintf(path, sizeof(path), "%s/NATIVE.AUD", cd_root());
	file = fopen(path, "rb");
	if (!file)
		return -1;
	if (fread(header, 1, 12, file) != 12 || memcmp(header, "VNA1", 4) != 0) {
		fclose(file);
		return -1;
	}
	entry_count = header[4] | (header[5] << 8);
	title_id = header[6] | (header[7] << 8);
	click_id = header[8] | (header[9] << 8);
	back_id = header[10] | (header[11] << 8);
	if (entry_count > 256 || fread(loops, 1, entry_count, file) != (size_t)entry_count) {
		fclose(file);
		return -1;
	}
	for (i = 0; i < entry_count; i++) {
		pcm_ids[i] = (loops[i] & 2) != 0;
		loops[i] &= 1;
	}
	fclose(file);
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
		return -1;
	decode_mutex = SDL_CreateMutex();
	ring_mutex = SDL_CreateMutex();
	decode_sem = SDL_CreateSemaphore(0);
	if (!decode_mutex || !ring_mutex || !decode_sem)
		return -1;
	if (!load_ui_clip(&ui_clips[0], click_id) || !load_ui_clip(&ui_clips[1], back_id))
#if SDL_TARGET_PCM_STEREO || SDL_TARGET_HD_PORT
		return audio_init_failed();
#else
		return -1;
#endif
	for (i = 0; i < VOICES; i++)
		voices[i].id = -1;
	for (i = 0; i < 6; i++)
		buses[i].value = buses[i].target = 255;
	for (i = 0; i < 2; i++)
		level_gain[i].value = level_gain[i].target = 65536;
	SDL_zero(spec);
	spec.freq = RATE;
	spec.channels = 2;
	spec.format = AUDIO_S16SYS;
	spec.samples = SDL_AUDIO_SAMPLES;
	spec.callback = mix;
	device = SDL_OpenAudioDevice(NULL, 0, &spec, NULL, 0);
	if (!device)
#if SDL_TARGET_PCM_STEREO || SDL_TARGET_HD_PORT
		return audio_init_failed();
#else
		return -1;
#endif
	decode_running = 1;
#if defined(_EE)
	/* SDL da 6 KB de pila a un hilo de PS2: no caben el bloque de salida y los cuadros de stb_vorbis. */
	decode_thread = SDL_CreateThreadWithStackSize(decode_worker, "snoot-audio-decode", 64 * 1024, NULL);
#else
	decode_thread = SDL_CreateThread(decode_worker, "snoot-audio-decode", NULL);
#endif
	if (!decode_thread) {
		decode_running = 0;
		SDL_CloseAudioDevice(device);
		device = 0;
#if SDL_TARGET_PCM_STEREO || SDL_TARGET_HD_PORT
		return audio_init_failed();
#else
		return -1;
#endif
	}
#if defined(_EE)
	SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH);
#endif
	SDL_PauseAudioDevice(device, 0);
#ifdef VN_TRACE
	printf("audio: native OGG streaming 44100 stereo, %d entries, title=%d\n", entry_count, title_id);
#endif
	return 0;
}

#if defined(__PSL1GHT__) || defined(__PROSPERO__)
/* RPCS3 marca access violation al salir (en PS5 el payload no devolveria el control a elfldr con la pantalla
 * congelada): el exit(0) del AUTOTEST (input.c) termina el proceso con el hilo de decodificacion y el de mezcla de
 * decodificacion y el de mezcla de SDL todavia vivos. Se apaga primero el decodificador, que lee decode_running al
 * final de cada vuelta y sale solo, y despues el dispositivo, que para la mezcla. main.c lo registra con atexit. */
void audio_native_shutdown(void)
{
	if (!device)
		return;
	decode_running = 0;
	if (decode_sem)
		SDL_SemPost(decode_sem);
	SDL_WaitThread(decode_thread, NULL);
	decode_thread = NULL;
	SDL_CloseAudioDevice(device);
	device = 0;
}
#endif

void audio_music_play(int id, int fade, int flags)
{
	int old, slot;
	ogg_int64_t position = 0;
	if (!device || id < 0 || id >= entry_count)
		return;
#if defined(_EE)
	SDL_LockAudioDevice(device);
	SDL_LockMutex(ring_mutex);
	old = current;
	slot = current == 0 ? 1 : 0;
	if (old >= 0 && (flags & 2) && voices[old].open && opening_slot != old) {
		position =
		    ov_pcm_tell(&voices[old].file) - (voices[old].count - voices[old].pos) - voices[old].ring_count;
		if (position < 0)
			position = 0;
	}
	voices[slot].paused = 1;
	open_reqs[slot].active = 1;
	open_reqs[slot].cancel = 0;
	open_reqs[slot].id = id;
	open_reqs[slot].loop = loops[id];
	open_reqs[slot].channel = 0;
	open_reqs[slot].fade = fade;
	open_reqs[slot].is_music = 1;
	open_reqs[slot].is_queue = 0;
	open_reqs[slot].old_slot = old;
	open_reqs[slot].seek_pos = position;
	if (old >= 0 && old != slot) {
		if (fade > 0)
			gain_set(&voices[old].gain, 0, fade);
		else
			voices[old].paused = 1;
	}
	current = slot;
	queued = -1;
	SDL_UnlockMutex(ring_mutex);
	SDL_UnlockAudioDevice(device);
	if (decode_sem)
		SDL_SemPost(decode_sem);
	return;
#endif
	SDL_LockMutex(decode_mutex);
	SDL_LockAudioDevice(device);
	old = current;
	slot = current == 0 ? 1 : 0;
	if (old >= 0 && (flags & 2) && voices[old].open) {
		int buffered;
		position = ov_pcm_tell(&voices[old].file) - (voices[old].count - voices[old].pos);
		SDL_LockMutex(ring_mutex);
		buffered = voices[old].ring_count;
		SDL_UnlockMutex(ring_mutex);
		position -= buffered;
		if (position < 0)
			position = 0;
	}
	close_stream(&voices[slot]);
	voices[slot].paused = 1;
	opening_slot = slot;
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);

	if (open_stream(&voices[slot], id, loops[id], 0)) {
		ogg_int64_t total = ov_pcm_total(&voices[slot].file, -1);
		if (position > 0 && total > 0) {
			ov_pcm_seek(&voices[slot].file, position % total);
			voices[slot].pos = voices[slot].count = 0;
		}
		prime_stream(slot);
		SDL_LockMutex(decode_mutex);
		SDL_LockAudioDevice(device);
		opening_slot = -1;
		if (fade > 0) {
			voices[slot].gain.value = 0;
			gain_set(&voices[slot].gain, 65536, fade);
		}
		voices[slot].paused = 0;
		if (old >= 0) {
			if (fade > 0)
				gain_set(&voices[old].gain, 0, fade);
			else
				close_stream(&voices[old]);
		}
		current = slot;
		queued = -1;
		SDL_UnlockAudioDevice(device);
		SDL_UnlockMutex(decode_mutex);
		return;
	}
	SDL_LockMutex(decode_mutex);
	opening_slot = -1;
	SDL_UnlockMutex(decode_mutex);
}

#if defined(__PSL1GHT__) && defined(VN_TRACE)
extern void ps3_trace_mark(const char *stage);
#endif

void audio_update(void)
{
	int i;
#if defined(__PSL1GHT__) && defined(VN_TRACE)
	ps3_trace_mark("audio_update enter");
#endif
	if (!device)
#if defined(__PSL1GHT__) && defined(VN_TRACE)
	{
		ps3_trace_mark("audio_update leave (no device)");
		return;
	}
#else
		return;
#endif
	/* Si el decodificador esta leyendo del disco (hasta ~100 ms con el cerrojo), la limpieza espera al proximo
	 * cuadro en vez de parar el juego. Una bandera y no SDL_TryLockMutex, que en el SDL de PS2 espera igual. */
	if (decode_busy)
#if defined(__PSL1GHT__) && defined(VN_TRACE)
	{
		ps3_trace_mark("audio_update leave (decoder busy)");
		return;
	}
#else
		return;
#endif
#if defined(__PSL1GHT__) && defined(VN_TRACE)
	ps3_trace_mark("decode_mutex lock enter");
#endif
	SDL_LockMutex(decode_mutex);
#if defined(__PSL1GHT__) && defined(VN_TRACE)
	ps3_trace_mark("decode_mutex lock acquired");
	ps3_trace_mark("audio device lock enter");
#endif
	SDL_LockAudioDevice(device);
#if defined(__PSL1GHT__) && defined(VN_TRACE)
	ps3_trace_mark("audio device lock acquired");
#endif
#ifdef VN_TRACE
	{
		static Uint32 last;
		Uint32 now = SDL_GetTicks();
		if (now - last >= 2000) {
			printf(
			    "audio: timing time=%lu calls=%lu frames=%lu cpu_ms=%lu max_ms=%lu late=%lu underrun=%lu "
			    "underrun_calls=%lu ring_min=%d last_ur=v%d/id%d/av%d@%lu\n",
			    (unsigned long)now, (unsigned long)mix_calls, (unsigned long)mix_frames,
			    (unsigned long)mix_ms, (unsigned long)mix_max_ms, (unsigned long)mix_late,
			    (unsigned long)mix_underruns, (unsigned long)mix_underrun_calls, mix_ring_min,
			    mix_last_ur_voice, mix_last_ur_id, mix_last_ur_avail, (unsigned long)mix_last_ur_time);
			printf("audio: decode_ms=%lu blocks=%lu max_block_ms=%lu\n", (unsigned long)decode_ms,
			       (unsigned long)decode_blocks, (unsigned long)decode_max_ms);
			printf("audio: signal raw=%d gain=%d bus=%d music=%d sfx=%d clips=%lu\n", mix_raw_peak,
			       mix_gain_peak, mix_bus_peak, music_level, sfx_level, (unsigned long)mix_clipped);
			last = now;
		}
	}
#endif
	if (current >= 0 && voices[current].finished) {
		queued = -1;
		current = -1;
	}
	for (i = 0; i < VOICES; i++)
		if (voices[i].finished)
			close_stream(&voices[i]);
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);
#if defined(__PSL1GHT__) && defined(VN_TRACE)
	ps3_trace_mark("audio_update leave");
#endif
}

void audio_music_queue(int id)
{
	int slot;
	if (!device || id < 0 || id >= entry_count)
		return;
#if defined(_EE)
	SDL_LockAudioDevice(device);
	SDL_LockMutex(ring_mutex);
	if (current < 0) {
		SDL_UnlockMutex(ring_mutex);
		SDL_UnlockAudioDevice(device);
		audio_music_play(id, 0, 0);
		return;
	}
	slot = current == 0 ? 1 : 0;
	voices[slot].paused = 1;
	open_reqs[slot].active = 1;
	open_reqs[slot].cancel = 0;
	open_reqs[slot].id = id;
	open_reqs[slot].loop = loops[id];
	open_reqs[slot].channel = 0;
	open_reqs[slot].fade = 0;
	open_reqs[slot].is_music = 1;
	open_reqs[slot].is_queue = 1;
	open_reqs[slot].old_slot = -1;
	open_reqs[slot].seek_pos = 0;
	SDL_UnlockMutex(ring_mutex);
	SDL_UnlockAudioDevice(device);
	if (decode_sem)
		SDL_SemPost(decode_sem);
	return;
#endif
	SDL_LockMutex(decode_mutex);
	SDL_LockAudioDevice(device);
	if (current < 0) { /* `current` solo lo cambia este hilo, o el mezclador al terminar la pista */
		SDL_UnlockAudioDevice(device);
		SDL_UnlockMutex(decode_mutex);
		audio_music_play(id, 0, 0);
		return;
	}
	slot = current == 0 ? 1 : 0;
	close_stream(&voices[slot]);
	voices[slot].paused = 1;
	opening_slot = slot;
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);

	if (open_stream(&voices[slot], id, loops[id], 0)) {
		prime_stream(slot);
		SDL_LockMutex(decode_mutex);
		SDL_LockAudioDevice(device);
		opening_slot = -1;
		if (current >= 0) {
			queued = slot;
			voices[slot].paused = 1;
			voices[current].loop = 0;
		} else {
			voices[slot].paused = 0;
			current = slot;
		}
		SDL_UnlockAudioDevice(device);
		SDL_UnlockMutex(decode_mutex);
		return;
	}
	SDL_LockMutex(decode_mutex);
	opening_slot = -1;
	SDL_UnlockMutex(decode_mutex);
}

void audio_music_stop(int fade)
{
	int i;
	if (!device)
		return;
	SDL_LockMutex(decode_mutex);
	SDL_LockAudioDevice(device);
#if defined(_EE)
	SDL_LockMutex(ring_mutex);
	for (i = 0; i < 2; i++) {
		open_reqs[i].active = 0;
		open_reqs[i].cancel = 1;
	}
	SDL_UnlockMutex(ring_mutex);
#endif
	for (i = 0; i < 2; i++) {
		if (fade > 0)
			gain_set(&voices[i].gain, 0, fade);
		else
			close_stream(&voices[i]);
	}
	current = queued = -1;
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);
}

void audio_ambient_play(int slot, int id, int fade)
{
	int voice_idx;
	if (!device || slot < 0 || slot >= 4)
		return;
	voice_idx = AMBIENT_A + slot;
#if defined(_EE)
	SDL_LockAudioDevice(device);
	SDL_LockMutex(ring_mutex);
	voices[voice_idx].paused = 1;
	open_reqs[voice_idx].active = 1;
	open_reqs[voice_idx].cancel = 0;
	open_reqs[voice_idx].id = id;
	open_reqs[voice_idx].loop = 1;
	open_reqs[voice_idx].channel = slot + 1;
	open_reqs[voice_idx].fade = fade;
	open_reqs[voice_idx].is_music = 0;
	open_reqs[voice_idx].is_queue = 0;
	open_reqs[voice_idx].old_slot = -1;
	open_reqs[voice_idx].seek_pos = 0;
	SDL_UnlockMutex(ring_mutex);
	SDL_UnlockAudioDevice(device);
	if (decode_sem)
		SDL_SemPost(decode_sem);
	return;
#endif
	SDL_LockMutex(decode_mutex);
	SDL_LockAudioDevice(device);
	close_stream(&voices[voice_idx]);
	voices[voice_idx].paused = 1;
	opening_slot = voice_idx;
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);

	if (open_stream(&voices[voice_idx], id, 1, slot + 1)) {
		prime_stream(voice_idx);
		SDL_LockMutex(decode_mutex);
		SDL_LockAudioDevice(device);
		opening_slot = -1;
		if (fade > 0) {
			voices[voice_idx].gain.value = 0;
			gain_set(&voices[voice_idx].gain, 65536, fade);
		}
		voices[voice_idx].paused = 0;
		SDL_UnlockAudioDevice(device);
		SDL_UnlockMutex(decode_mutex);
		return;
	}
	SDL_LockMutex(decode_mutex);
	opening_slot = -1;
	SDL_UnlockMutex(decode_mutex);
}

void audio_ambient_stop(int slot, int fade)
{
	if (!device || slot < 0 || slot >= 4)
		return;
	SDL_LockMutex(decode_mutex);
	SDL_LockAudioDevice(device);
#if defined(_EE)
	SDL_LockMutex(ring_mutex);
	open_reqs[AMBIENT_A + slot].active = 0;
	open_reqs[AMBIENT_A + slot].cancel = 1;
	SDL_UnlockMutex(ring_mutex);
#endif
	if (fade > 0)
		gain_set(&voices[AMBIENT_A + slot].gain, 0, fade);
	else
		close_stream(&voices[AMBIENT_A + slot]);
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);
}

void audio_sfx_play(int id)
{
	int voice_idx;
	if (!device)
		return;
#if defined(_EE)
	SDL_LockAudioDevice(device);
	SDL_LockMutex(ring_mutex);
	voice_idx = SFX_A + next_sfx;
	next_sfx = (next_sfx + 1) % 8;
	voices[voice_idx].paused = 1;
	open_reqs[voice_idx].active = 1;
	open_reqs[voice_idx].cancel = 0;
	open_reqs[voice_idx].id = id;
	open_reqs[voice_idx].loop = 0;
	open_reqs[voice_idx].channel = AUDIO_CH_SFX;
	open_reqs[voice_idx].fade = 0;
	open_reqs[voice_idx].is_music = 0;
	open_reqs[voice_idx].is_queue = 0;
	open_reqs[voice_idx].old_slot = -1;
	open_reqs[voice_idx].seek_pos = 0;
	SDL_UnlockMutex(ring_mutex);
	SDL_UnlockAudioDevice(device);
	if (decode_sem)
		SDL_SemPost(decode_sem);
	return;
#endif
	SDL_LockMutex(decode_mutex);
	SDL_LockAudioDevice(device);
	voice_idx = SFX_A + next_sfx;
	next_sfx = (next_sfx + 1) % 8;
	close_stream(&voices[voice_idx]);
	voices[voice_idx].paused = 1;
	opening_slot = voice_idx;
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);

	if (open_stream(&voices[voice_idx], id, 0, AUDIO_CH_SFX)) {
		prime_stream(voice_idx);
		SDL_LockMutex(decode_mutex);
		SDL_LockAudioDevice(device);
		opening_slot = -1;
		voices[voice_idx].paused = 0;
		SDL_UnlockAudioDevice(device);
		SDL_UnlockMutex(decode_mutex);
		return;
	}
	SDL_LockMutex(decode_mutex);
	opening_slot = -1;
	SDL_UnlockMutex(decode_mutex);
}
void audio_sfx_stop_fade(int fade)
{
	int i;
	if (!device)
		return;
	SDL_LockMutex(decode_mutex);
	SDL_LockAudioDevice(device);
#if defined(_EE)
	SDL_LockMutex(ring_mutex);
	for (i = SFX_A; i < UI_VOICE; i++) {
		open_reqs[i].active = 0;
		open_reqs[i].cancel = 1;
	}
	SDL_UnlockMutex(ring_mutex);
#endif
	for (i = SFX_A; i < UI_VOICE; i++) {
		if (fade > 0)
			gain_set(&voices[i].gain, 0, fade);
		else
			close_stream(&voices[i]);
	}
	SDL_UnlockAudioDevice(device);
	SDL_UnlockMutex(decode_mutex);
}
void audio_sfx_stop(void)
{
	audio_sfx_stop_fade(0);
}
void audio_stop_all(void)
{
	int i;
	audio_music_stop(0);
	audio_sfx_stop();
	for (i = 0; i < 4; i++)
		audio_ambient_stop(i, 0);
}
void audio_volume(int channel, int volume, int time)
{
	if (!device || channel < 0 || channel > 5)
		return;
	SDL_LockAudioDevice(device);
	gain_set(&buses[channel], volume, time);
	SDL_UnlockAudioDevice(device);
}
void audio_set_levels(int music, int effects)
{
	int targets[2];
	int i;
	if (!device)
		return;
	if (music < 0)
		music = 0;
	else if (music > 10)
		music = 10;
	if (effects < 0)
		effects = 0;
	else if (effects > 10)
		effects = 10;
	targets[0] = music * 65536 / 10;
	targets[1] = effects * 65536 / 10;
	SDL_LockAudioDevice(device);
	music_level = music;
	sfx_level = effects;
	for (i = 0; i < 2; i++)
		if (level_gain[i].target != targets[i])
			gain_set(&level_gain[i], targets[i], 1);
	SDL_UnlockAudioDevice(device);
}
int audio_music_current(void)
{
	int id;
	if (!device)
		return -1;
	SDL_LockAudioDevice(device);
#if defined(_EE)
	SDL_LockMutex(ring_mutex);
	if (current >= 0 && open_reqs[current].active)
		id = open_reqs[current].id;
	else
		id = current >= 0 ? voices[current].id : -1;
	SDL_UnlockMutex(ring_mutex);
#else
	id = current >= 0 ? voices[current].id : -1;
#endif
	SDL_UnlockAudioDevice(device);
	return id;
}
int audio_ambient_current(int slot)
{
	int id;
	if (!device || slot < 0 || slot >= 4)
		return -1;
	SDL_LockAudioDevice(device);
#if defined(_EE)
	SDL_LockMutex(ring_mutex);
	id = open_reqs[AMBIENT_A + slot].active ? open_reqs[AMBIENT_A + slot].id : voices[AMBIENT_A + slot].id;
	SDL_UnlockMutex(ring_mutex);
#else
	id = voices[AMBIENT_A + slot].id;
#endif
	SDL_UnlockAudioDevice(device);
	return id;
}
int audio_ambient_missing(int slot, int id)
{
	return audio_ambient_current(slot) != id;
}
int audio_sfx_missing(int id)
{
	(void)id;
	return 0;
}
void audio_preload(int id)
{
	(void)id;
}
int audio_loading(void)
{
	return 0;
}
void audio_cd_begin(void)
{
}
void audio_cd_end(void)
{
}
void audio_batch_begin(void)
{
}
void audio_batch_end(void)
{
}
int audio_cd_paused(void)
{
	return 0;
}
void audio_video_begin(void)
{
}
void audio_video_end(int frames)
{
	(void)frames;
}
void audio_native_title(void)
{
	audio_music_play(title_id, 0, 0);
}
void audio_native_ui(int back)
{
	if (!device)
		return;
	SDL_LockAudioDevice(device);
	close_stream(&voices[UI_VOICE]);
	voices[UI_VOICE].clip = ui_clips[back != 0].samples;
	voices[UI_VOICE].clip_frames = ui_clips[back != 0].frames;
	voices[UI_VOICE].id = back ? back_id : click_id;
	voices[UI_VOICE].channel = AUDIO_CH_SFX;
	voices[UI_VOICE].gain.value = voices[UI_VOICE].gain.target = 65536;
	SDL_UnlockAudioDevice(device);
}
#endif
