// Lector de discos CHD para rcheevos (PS1, Sega CD, PC Engine CD, etc.)
// Usa libchdr. Cualquier otra extension se delega al lector por defecto
// (cue/bin/iso/gdi) para no romper nada.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>

#include "rc_hash.h"
#include "libchdr/chd.h"
#include "libchdr/cdrom.h"

#include "ra_chd.h"

#define MAX_TRACKS 99

typedef struct {
	int num;            // numero de pista (1..99)
	int is_data;
	int sector_size;    // bytes que ocupa el sector dentro del frame
	int data_offset;    // donde empieza el payload de 2048 bytes
	uint32_t frames;    // frames de la pista guardados en el CHD
	uint32_t chd_start; // frame de inicio dentro del CHD
	uint32_t lba_start; // LBA absoluto donde empieza la pista (despues del pregap)
} chd_track;

typedef struct {
	chd_file* chd;
	const chd_header* hdr;
	chd_track tracks[MAX_TRACKS];
	int track_count;
	chd_track* cur;
	uint8_t* hunk;
	uint32_t hunk_num;
	uint32_t frames_per_hunk;
} chd_disc;

static struct rc_hash_cdreader def_reader;
static int def_ready = 0;

static int is_chd(const char* path) {
	size_t n = path ? strlen(path) : 0;
	return n > 4 && strcasecmp(path + n - 4, ".chd") == 0;
}

static void set_type(chd_track* t, const char* type) {
	t->is_data = 1;
	t->sector_size = 2352;
	t->data_offset = 16;
	if (!strcmp(type, "MODE1")) { t->sector_size = 2048; t->data_offset = 0; }
	else if (!strcmp(type, "MODE1_RAW")) { t->sector_size = 2352; t->data_offset = 16; }
	else if (!strcmp(type, "MODE2")) { t->sector_size = 2336; t->data_offset = 8; }
	else if (!strcmp(type, "MODE2_FORM1")) { t->sector_size = 2048; t->data_offset = 0; }
	else if (!strcmp(type, "MODE2_FORM2")) { t->sector_size = 2324; t->data_offset = 0; }
	else if (!strcmp(type, "MODE2_FORM_MIX")) { t->sector_size = 2336; t->data_offset = 8; }
	else if (!strcmp(type, "MODE2_RAW")) { t->sector_size = 2352; t->data_offset = 24; }
	else if (!strcmp(type, "AUDIO")) { t->is_data = 0; t->sector_size = 2352; t->data_offset = 0; }
}

static int parse_tracks(chd_disc* d) {
	char buf[256];
	uint32_t chd_frame = 0, lba = 0;
	int i;

	d->track_count = 0;
	for (i = 0; i < MAX_TRACKS; i++) {
		int num = 0, frames = 0, pregap = 0, postgap = 0;
		char type[32] = "", sub[32] = "", pgtype[32] = "", pgsub[32] = "";
		chd_track* t;
		uint32_t len = 0;
		int pregap_in_file = 0;

		if (chd_get_metadata(d->chd, CDROM_TRACK_METADATA2_TAG, i, buf, sizeof(buf) - 1, &len, NULL, NULL) == CHDERR_NONE) {
			buf[len < sizeof(buf) - 1 ? len : sizeof(buf) - 1] = 0;
			if (sscanf(buf, CDROM_TRACK_METADATA2_FORMAT, &num, type, sub, &frames, &pregap, pgtype, pgsub, &postgap) < 4) break;
			pregap_in_file = (pgtype[0] == 'V');
		}
		else if (chd_get_metadata(d->chd, CDROM_TRACK_METADATA_TAG, i, buf, sizeof(buf) - 1, &len, NULL, NULL) == CHDERR_NONE) {
			buf[len < sizeof(buf) - 1 ? len : sizeof(buf) - 1] = 0;
			if (sscanf(buf, CDROM_TRACK_METADATA_FORMAT, &num, type, sub, &frames) < 4) break;
		}
		else break;

		t = &d->tracks[d->track_count++];
		memset(t, 0, sizeof(*t));
		t->num = num;
		t->frames = frames;
		set_type(t, type);

		// pregap que NO esta guardado en el CHD: cuenta en el LBA pero no ocupa frames
		if (!pregap_in_file) lba += pregap;
		t->chd_start = chd_frame;
		t->lba_start = lba;
		if (pregap_in_file) t->lba_start += pregap;

		lba += frames + postgap;
		// cada pista se guarda en multiplos de 4 frames
		chd_frame += frames + ((CD_TRACK_PADDING - (frames % CD_TRACK_PADDING)) % CD_TRACK_PADDING);
	}
	return d->track_count;
}

static void* chd_open_track(const char* path, uint32_t track) {
	chd_disc* d;
	int i;

	if (!is_chd(path)) {
		if (def_reader.open_track) return def_reader.open_track(path, track);
		return NULL;
	}

	d = (chd_disc*)calloc(1, sizeof(*d));
	if (!d) return NULL;
	d->hunk_num = 0xFFFFFFFFu;

	if (chd_open(path, CHD_OPEN_READ, NULL, &d->chd) != CHDERR_NONE) { free(d); return NULL; }
	d->hdr = chd_get_header(d->chd);
	if (!d->hdr || d->hdr->hunkbytes < CD_FRAME_SIZE || (d->hdr->hunkbytes % CD_FRAME_SIZE) != 0) goto fail;
	d->frames_per_hunk = d->hdr->hunkbytes / CD_FRAME_SIZE;
	if (parse_tracks(d) <= 0) goto fail;

	d->hunk = (uint8_t*)malloc(d->hdr->hunkbytes);
	if (!d->hunk) goto fail;

	if (track == 0) track = RC_HASH_CDTRACK_LARGEST;
	if (track == RC_HASH_CDTRACK_FIRST_DATA) {
		for (i = 0; i < d->track_count; i++) if (d->tracks[i].is_data) { d->cur = &d->tracks[i]; break; }
	}
	else if (track == RC_HASH_CDTRACK_LAST) {
		d->cur = &d->tracks[d->track_count - 1];
	}
	else if (track == RC_HASH_CDTRACK_LARGEST) {
		for (i = 0; i < d->track_count; i++)
			if (!d->cur || d->tracks[i].frames > d->cur->frames) d->cur = &d->tracks[i];
	}
	else if (track == RC_HASH_CDTRACK_FIRST_OF_SECOND_SESSION) {
		d->cur = NULL; // no soportado en CHD de CD normal
	}
	else {
		for (i = 0; i < d->track_count; i++) if ((uint32_t)d->tracks[i].num == track) { d->cur = &d->tracks[i]; break; }
	}
	if (!d->cur) goto fail;
	return d;

fail:
	if (d->hunk) free(d->hunk);
	chd_close(d->chd);
	free(d);
	return NULL;
}

static int load_frame(chd_disc* d, uint32_t frame, const uint8_t** out) {
	uint32_t hunk = frame / d->frames_per_hunk;
	if (hunk != d->hunk_num) {
		if (hunk >= d->hdr->hunkcount) return 0;
		if (chd_read(d->chd, hunk, d->hunk) != CHDERR_NONE) { d->hunk_num = 0xFFFFFFFFu; return 0; }
		d->hunk_num = hunk;
	}
	*out = d->hunk + (size_t)(frame % d->frames_per_hunk) * CD_FRAME_SIZE;
	return 1;
}

static size_t chd_read_sector(void* handle, uint32_t sector, void* buffer, size_t requested) {
	chd_disc* d = (chd_disc*)handle;
	uint8_t* out = (uint8_t*)buffer;
	size_t total = 0;
	if (!d || !d->cur) return 0;
	if (d->cur->sector_size < 2048) return 0;

	while (requested > 0) {
		const uint8_t* frame;
		size_t n = requested > 2048 ? 2048 : requested;
		uint32_t rel;
		if (sector < d->cur->lba_start) break;
		rel = sector - d->cur->lba_start;
		if (rel >= d->cur->frames) break;
		if (!load_frame(d, d->cur->chd_start + rel, &frame)) break;
		memcpy(out, frame + d->cur->data_offset, n);
		out += n;
		total += n;
		requested -= n;
		sector++;
	}
	return total;
}

static void chd_close_track(void* handle) {
	chd_disc* d = (chd_disc*)handle;
	if (!d) return;
	// un handle del lector por defecto no pasa por aqui: cada lector cierra el suyo
	if (d->chd) chd_close(d->chd);
	if (d->hunk) free(d->hunk);
	free(d);
}

static uint32_t chd_first_track_sector(void* handle) {
	chd_disc* d = (chd_disc*)handle;
	return (d && d->cur) ? d->cur->lba_start : 0;
}

// Los handles de CHD y del lector por defecto se distinguen con una marca al inicio
// del bloque: se envuelve todo en un contenedor para saber a quien devolver.
typedef struct { uint32_t magic; void* inner; int is_chd; } wrap;
#define WRAP_MAGIC 0x52414344u

static void* w_open(const char* path, uint32_t track) {
	wrap* w;
	void* h = chd_open_track(path, track);
	if (!h) return NULL;
	w = (wrap*)calloc(1, sizeof(*w));
	if (!w) return NULL;
	w->magic = WRAP_MAGIC;
	w->inner = h;
	w->is_chd = is_chd(path);
	return w;
}
static size_t w_read(void* h, uint32_t sector, void* buf, size_t n) {
	wrap* w = (wrap*)h;
	if (!w) return 0;
	return w->is_chd ? chd_read_sector(w->inner, sector, buf, n) : def_reader.read_sector(w->inner, sector, buf, n);
}
static void w_close(void* h) {
	wrap* w = (wrap*)h;
	if (!w) return;
	if (w->is_chd) chd_close_track(w->inner); else def_reader.close_track(w->inner);
	free(w);
}
static uint32_t w_first(void* h) {
	wrap* w = (wrap*)h;
	if (!w) return 0;
	return w->is_chd ? chd_first_track_sector(w->inner) : def_reader.first_track_sector(w->inner);
}

void RA_initCdReader(void) {
	struct rc_hash_cdreader r;
	if (!def_ready) { rc_hash_get_default_cdreader(&def_reader); def_ready = 1; }
	r.open_track = w_open;
	r.read_sector = w_read;
	r.close_track = w_close;
	r.first_track_sector = w_first;
	rc_hash_init_custom_cdreader(&r);
}
