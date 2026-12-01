// musicd: background music daemon for MinUI (ffmpeg | aplay), pinned to one CPU core.
// usage: musicd.elf <userdata_dir> <bin_dir>
// control: write text lines to /tmp/musicd.cmd   status: /tmp/musicd.status
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <sched.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/select.h>

#define FIFO_PATH   "/tmp/musicd.cmd"
#define STATUS_PATH "/tmp/musicd.status"
#define PID_PATH    "/tmp/musicd.pid"
#define PLAYING_FLAG "/tmp/musicd.playing"
#define ACTIVE_FLAG "/tmp/musicd.active"
#define SCAN_PATH "/tmp/musicd.scan"
#define LIST_PATH "/tmp/musicd.list"
#define COVER_PATH  "/tmp/musicd_cover.png"
#define MAXQ 20000

static char userdir[512], bindir[512], qfile[600], sfile[600];
static char **queue; static int qn = 0;
static int *order; // play order (indexes into queue)
static int cur = -1; // position in order[]
static int state = 0; // 0 stop 1 play 2 pause
static int shuffle = 0, repeat = 0; // repeat 0 off 1 all 2 one
static pid_t child = 0;
static double pos_acc = 0, dur = 0; static double t0 = 0;
static char artist[256], album[256], title[256];
static int has_cover = 0;
static int dirty = 1;

static double nowsec(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double play_speed = 1.0;   // audiobooks can play faster or slower; positions are always in the time of the file
static double curpos(void) { return pos_acc + (state == 1 ? (nowsec() - t0) * play_speed : 0); }
static void mark(void) { t0 = nowsec(); }

static volatile sig_atomic_t got_term = 0;

/* ---------------- audiobooks: saved positions ---------------- */
#define BOOKS_DEFAULT "/storage/roms/Audiobooks"
static char books_root[640], posfile[640], lastfile[640];
typedef struct { char *path; double pos, dur; } BPos;
static BPos *bpos = NULL; static int bpn = 0;
static char playing_path[1100];
static int bspeed = 100;   // speed of audiobooks in percent: 50, 100, 150 or 200
static char speedfile[640];
static char selfpath[512];
static int vis_delay = 900;   // ms the spectrum waits so it matches what is heard (pipe + aplay buffer + bluetooth)
static double last_book_save = 0;

static int is_book(const char *p) {
	size_t l = strlen(books_root);
	return l && !strncmp(p, books_root, l) && p[l] == '/';
}
static BPos *bfind(const char *p) { for (int i = 0; i < bpn; i++) if (!strcmp(bpos[i].path, p)) return &bpos[i]; return NULL; }
static void bsave(void) {
	char tmp[700]; snprintf(tmp, sizeof tmp, "%s.tmp", posfile);
	FILE *f = fopen(tmp, "w"); if (!f) return;
	for (int i = 0; i < bpn; i++) fprintf(f, "%s\t%.1f\t%.1f\n", bpos[i].path, bpos[i].pos, bpos[i].dur);
	fflush(f); fsync(fileno(f)); fclose(f);
	rename(tmp, posfile);
}
static void bload(void) {
	FILE *f = fopen(posfile, "r"); if (!f) return;
	char ln[1400];
	while (fgets(ln, sizeof ln, f)) {
		size_t n = strlen(ln); while (n && (ln[n - 1] == '\n' || ln[n - 1] == '\r')) ln[--n] = 0;
		char *t2 = strrchr(ln, '\t'); if (!t2) continue; *t2++ = 0;
		char *t1 = strrchr(ln, '\t'); if (!t1) continue; *t1++ = 0;
		bpos = realloc(bpos, sizeof(BPos) * (bpn + 1));
		bpos[bpn].path = strdup(ln); bpos[bpn].pos = atof(t1); bpos[bpn].dur = atof(t2); bpn++;
	}
	fclose(f);
}
static void bpos_set(const char *p, double pos, double d) {
	BPos *b = bfind(p);
	if (!b) { bpos = realloc(bpos, sizeof(BPos) * (bpn + 1)); b = &bpos[bpn++]; b->path = strdup(p); }
	b->pos = pos; b->dur = d;
	bsave();
}
static void bpos_del(const char *p) {
	for (int i = 0; i < bpn; i++) if (!strcmp(bpos[i].path, p)) {
		free(bpos[i].path); memmove(bpos + i, bpos + i + 1, sizeof(BPos) * (bpn - i - 1)); bpn--; bsave(); return;
	}
}

static void sq(const char *s, char *out, size_t n) { // shell single-quote
	size_t j = 0; out[j++] = '\'';
	for (; *s && j + 6 < n; s++) { if (*s == '\'') { memcpy(out + j, "'\\''", 4); j += 4; } else out[j++] = *s; }
	out[j++] = '\''; out[j] = 0;
}

/* An audiobook is not part of the music queue: while one plays, the music queue is kept aside (mq_*) and the
 * working queue holds only the book. */
static int book_mode = 0;
static char **mq_queue = NULL; static int mq_qn = 0; static int *mq_order = NULL; static int mq_cur = -1;
static void qswap(void) {
	char **a = queue; queue = mq_queue; mq_queue = a;
	int b = qn; qn = mq_qn; mq_qn = b;
	int *o = order; order = mq_order; mq_order = o;
	int c = cur; cur = mq_cur; mq_cur = c;
}
static void save_queue(void) {
	char tmp[620]; snprintf(tmp, sizeof tmp, "%s.tmp", qfile);
	FILE *f = fopen(tmp, "w"); if (!f) return;
	char **qq = book_mode ? mq_queue : queue; int nn = book_mode ? mq_qn : qn;   // an audiobook is never part of the queue
	for (int i = 0; i < nn; i++) fprintf(f, "%s\n", qq[i]);
	fclose(f); rename(tmp, qfile);
}

static void make_order(int keep_current_track) {
	int curtrack = (cur >= 0 && cur < qn && order) ? order[cur] : -1;
	free(order); order = malloc(sizeof(int) * (qn ? qn : 1));
	for (int i = 0; i < qn; i++) order[i] = i;
	if (shuffle) {
		for (int i = qn - 1; i > 0; i--) { int j = rand() % (i + 1); int t = order[i]; order[i] = order[j]; order[j] = t; }
	}
	cur = -1;
	if (keep_current_track && curtrack >= 0) {
		for (int i = 0; i < qn; i++) if (order[i] == curtrack) {
			int t = order[0]; order[0] = order[i]; order[i] = t; cur = 0; break;
		}
	}
}

// saves the position of the audiobook that is playing (or paused); called often so it survives a reboot
static void book_save(void) {
	if (state == 0 || !playing_path[0] || !is_book(playing_path)) return;
	double p = curpos();
	if (dur > 0 && p > dur) p = dur;
	if (p < 0) p = 0;
	bpos_set(playing_path, p, dur);
	last_book_save = nowsec();
}
// the track ended by itself: a finished book is stored as "finished" (position = duration)
static void book_finish(void) {
	if (!playing_path[0] || !is_book(playing_path)) return;
	double p = curpos();
	if (dur > 0 && p >= dur - 5) bpos_set(playing_path, dur, dur);
	else bpos_set(playing_path, p, dur);
}
static void remember_last(const char *path) {
	if (is_book(path)) {
		FILE *f = fopen(lastfile, "w");
		if (f) { fprintf(f, "%s\n", path); fclose(f); }
	} else unlink(lastfile);
}

static int chap_cnt;
static const char *chapter_at(double pos);
static void write_status(void) {
	char tmp[64]; snprintf(tmp, sizeof tmp, "%s.tmp", STATUS_PATH);
	FILE *f = fopen(tmp, "w"); if (!f) return;
	int track = (cur >= 0 && cur < qn && order) ? order[cur] : -1;
	if (book_mode) track = -1;
	fprintf(f, "state=%s\nshuffle=%d\nrepeat=%d\ncount=%d\nidx=%d\nbook=%d\nspeed=%d\npos=%d\ndur=%d\nartist=%s\nalbum=%s\ntitle=%s\ncover=%s\npath=%s\n",
		state == 1 ? "play" : state == 2 ? "pause" : "stop", shuffle, repeat, book_mode ? mq_qn : qn, track, book_mode, book_mode ? bspeed : 100,
		(int)curpos(), (int)dur, artist, (state != 0 && chap_cnt > 0 && is_book(playing_path)) ? chapter_at(curpos()) : album, title, has_cover ? COVER_PATH : "",
		state != 0 ? playing_path : "");
	fclose(f); rename(tmp, STATUS_PATH);
	if (state == 1) { int fd = open(PLAYING_FLAG, O_WRONLY | O_CREAT, 0644); if (fd >= 0) close(fd); }
	else unlink(PLAYING_FLAG);
	if (state != 0) { int fd = open(ACTIVE_FLAG, O_WRONLY | O_CREAT, 0644); if (fd >= 0) close(fd); }
	else unlink(ACTIVE_FLAG);
}

static void kill_child(void) {
	if (child > 0) {
		killpg(child, SIGCONT); killpg(child, SIGKILL);
		waitpid(child, NULL, 0);
		child = 0;
	}
}

static void trim(char *s) { size_t n = strlen(s); while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = 0; }

// ---- tags: the format ones (mp3, m4a...) and the stream ones (ogg, opus...) ----
typedef struct { char title[256], artist[256], album[256], aartist[256], composer[256], author[256], performer[256]; } Tg;
static void tg_put(Tg *t, const char *k, const char *v) {
	char *dst = NULL;
	if (!strcasecmp(k, "title")) dst = t->title;
	else if (!strcasecmp(k, "artist")) dst = t->artist;
	else if (!strcasecmp(k, "album")) dst = t->album;
	else if (!strcasecmp(k, "album_artist") || !strcasecmp(k, "albumartist")) dst = t->aartist;
	else if (!strcasecmp(k, "composer")) dst = t->composer;
	else if (!strcasecmp(k, "author")) dst = t->author;
	else if (!strcasecmp(k, "performer")) dst = t->performer;
	if (dst && !dst[0]) { snprintf(dst, 256, "%s", v); for (char *c = dst; *c; c++) if (*c == '\t') *c = ' '; }
}
static void tg_fill(Tg *to, const Tg *from) {
#define TGF(f) if (!to->f[0]) snprintf(to->f, 256, "%s", from->f)
	TGF(title); TGF(artist); TGF(album); TGF(aartist); TGF(composer); TGF(author); TGF(performer);
#undef TGF
}
// reads the tags of a file; returns its duration (0 when unknown)
static double probe_tags(const char *path, Tg *out) {
	Tg fm, st, cur; memset(&fm, 0, sizeof fm); memset(&st, 0, sizeof st); memset(&cur, 0, sizeof cur);
	double dr = 0; int in_stream = 0, st_done = 0;
	char q[1100], cmd[2400];
	sq(path, q, sizeof q);
	snprintf(cmd, sizeof cmd, "%s/ffprobe -v quiet -show_entries format=duration:format_tags:stream_tags -of default=nw=0 %s 2>/dev/null", bindir, q);
	FILE *p = popen(cmd, "r");
	if (p) {
		char ln[900];
		while (fgets(ln, sizeof ln, p)) {
			trim(ln);
			if (!strcmp(ln, "[STREAM]")) { in_stream = 1; memset(&cur, 0, sizeof cur); }
			else if (!strcmp(ln, "[/STREAM]")) {
				if (!st_done && (cur.title[0] || cur.artist[0] || cur.album[0])) { st = cur; st_done = 1; }   // the first stream that has tags (not a cover picture)
				in_stream = 0;
			}
			else if (!strncmp(ln, "duration=", 9)) dr = atof(ln + 9);
			else if (!strncasecmp(ln, "TAG:", 4)) {
				char *k = ln + 4, *eq = strchr(k, '=');
				if (!eq) continue;
				*eq = 0;
				tg_put(in_stream ? &cur : &fm, k, eq + 1);
			}
		}
		pclose(p);
	}
	tg_fill(&fm, &st);
	*out = fm;
	return dr;
}
// audiobook fields: book name, author and, when the file says so, the chapter (a title that is not the book's name)
static void book_fields(const Tg *t, const char *path, char *book, char *author, char *chapter) {
	const char *au = t->author[0] ? t->author : t->artist[0] ? t->artist : t->aartist[0] ? t->aartist : t->composer[0] ? t->composer : t->performer;
	snprintf(author, 256, "%s", au);
	if (t->album[0]) snprintf(book, 256, "%s", t->album);
	else if (t->title[0]) snprintf(book, 256, "%s", t->title);
	else {
		const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
		snprintf(book, 256, "%s", b);
		char *dd = strrchr(book, '.'); if (dd) *dd = 0;
	}
	if (t->album[0] && t->title[0] && strcasecmp(t->album, t->title)) snprintf(chapter, 256, "%s", t->title);
	else chapter[0] = 0;
}

// chapters of the file being played (m4b and others that carry them)
static double *chap_t = NULL; static char (*chap_n)[160] = NULL; static int chap_cnt = 0;
static void load_chapters(const char *q) {
	free(chap_t); free(chap_n); chap_t = NULL; chap_n = NULL; chap_cnt = 0;
	char cmd[2400];
	snprintf(cmd, sizeof cmd, "%s/ffprobe -v quiet -show_chapters -of default=nw=0 %s 2>/dev/null", bindir, q);
	FILE *p = popen(cmd, "r");
	if (!p) return;
	char ln[900], nm[160] = ""; double stt = -1; int cap = 0;
	while (fgets(ln, sizeof ln, p)) {
		trim(ln);
		if (!strcmp(ln, "[CHAPTER]")) { stt = -1; nm[0] = 0; }
		else if (!strncmp(ln, "start_time=", 11)) stt = atof(ln + 11);
		else if (!strncasecmp(ln, "TAG:title=", 10)) snprintf(nm, sizeof nm, "%s", ln + 10);
		else if (!strcmp(ln, "[/CHAPTER]") && stt >= 0 && chap_cnt < 3000) {
			if (chap_cnt >= cap) { cap = cap ? cap * 2 : 64; chap_t = realloc(chap_t, sizeof(double) * cap); chap_n = realloc(chap_n, sizeof(*chap_n) * cap); }
			chap_t[chap_cnt] = stt;
			if (nm[0]) snprintf(chap_n[chap_cnt], sizeof chap_n[0], "%s", nm);
			else snprintf(chap_n[chap_cnt], sizeof chap_n[0], "Chapter %d", chap_cnt + 1);
			chap_cnt++;
		}
	}
	pclose(p);
}
static const char *chapter_at(double pos) {
	int k = -1;
	for (int i = 0; i < chap_cnt; i++) { if (chap_t[i] <= pos + 0.5) k = i; else break; }
	return k >= 0 ? chap_n[k] : "";
}

static void load_meta(const char *path) {
	artist[0] = album[0] = title[0] = 0; dur = 0; has_cover = 0;
	char q[1100], cmd[2400];
	sq(path, q, sizeof q);
	Tg tg; double dd0 = probe_tags(path, &tg);
	if (dd0 > 0) dur = dd0;
	if (is_book(path)) {
		char bk[256], au[256], ch[256];
		book_fields(&tg, path, bk, au, ch);
		snprintf(title, sizeof title, "%s", bk);
		snprintf(artist, sizeof artist, "%s", au);
		snprintf(album, sizeof album, "%s", ch);
		load_chapters(q);
	} else {
		snprintf(artist, sizeof artist, "%s", tg.artist);
		snprintf(album, sizeof album, "%s", tg.album);
		snprintf(title, sizeof title, "%s", tg.title);
		free(chap_t); free(chap_n); chap_t = NULL; chap_n = NULL; chap_cnt = 0;
	}
	if (!title[0]) {
		const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
		snprintf(title, sizeof title, "%s", b);
		char *dd = strrchr(title, '.'); if (dd) *dd = 0;
	}
	unlink(COVER_PATH);
	snprintf(cmd, sizeof cmd, "%s/ffmpeg -v quiet -y -i %s -an -vframes 1 -vf scale=300:300:force_original_aspect_ratio=decrease %s >/dev/null 2>&1", bindir, q, COVER_PATH);
	system(cmd);
	has_cover = access(COVER_PATH, F_OK) == 0;
}

static void spawn_track(const char *path, int offset) {
	play_speed = is_book(path) ? bspeed / 100.0 : 1.0;
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		char q[1100], cmd[2400], ss[32] = "", af[48] = "";
		sq(path, q, sizeof q);
		if (offset > 0) snprintf(ss, sizeof ss, "-ss %d ", offset);
		if (is_book(path) && bspeed != 100) snprintf(af, sizeof af, "-af atempo=%.2f ", bspeed / 100.0);
		snprintf(cmd, sizeof cmd, "nice -n 5 %s/ffmpeg -v quiet %s-i %s -vn %s-ar 44100 -ac 2 -f s16le - 2>/dev/null | %s --tee %d 2>/dev/null | aplay -q -t raw -f S16_LE -r 44100 -c 2 --buffer-time=500000 - 2>/dev/null", bindir, ss, q, af, selfpath, vis_delay);
		int dn = open("/dev/null", O_RDWR); dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(1);
	}
	child = pid;
}

// resume=1: an audiobook continues from its saved position; resume=0: starts from the beginning
static void start_track(int resume) {
	book_save();
	kill_child();
	if (qn == 0 || cur < 0 || cur >= qn) { state = 0; pos_acc = 0; playing_path[0] = 0; write_status(); return; }
	const char *path = queue[order[cur]];
	int off = 0;
	if (resume && is_book(path)) {
		BPos *b = bfind(path);
		if (b && b->pos >= 3 && !(b->dur > 0 && b->pos >= b->dur - 10)) off = (int)b->pos;
	}
	spawn_track(path, off);
	state = 1; pos_acc = off; mark();
	snprintf(playing_path, sizeof playing_path, "%s", path);
	remember_last(path);
	load_meta(path);
	write_status();
}

// pausa: se libera el dispositivo de audio (los juegos pueden sonar); al reanudar se continua desde la posicion
static void do_pause(void) {
	if (state != 1) return;
	pos_acc = curpos();
	kill_child();
	state = 2;
	book_save();
}
static void do_resume(void) {
	if (state != 2) return;
	if (qn == 0 || cur < 0 || cur >= qn) { state = 0; pos_acc = 0; return; }
	spawn_track(queue[order[cur]], (int)pos_acc);
	state = 1; mark();
}

static void go(int c) { cur = c; start_track(1); }
static void go0(int c) { cur = c; start_track(0); }

// audiobook speed: 0.5x, 1.0x, 1.5x, 2.0x, kept for the next time
static void next_speed(void) {
	static const int sp[4] = { 50, 100, 150, 200 };
	int k = 1;
	for (int i = 0; i < 4; i++) if (sp[i] == bspeed) k = i;
	int nv = sp[(k + 1) % 4];
	if (state == 1 && book_mode && cur >= 0 && cur < qn) {
		double p = curpos();
		kill_child();
		bspeed = nv;
		spawn_track(queue[order[cur]], (int)p);
		pos_acc = p; mark();
	} else bspeed = nv;
	if (!book_mode) play_speed = 1.0;
	FILE *f = fopen(speedfile, "w"); if (f) { fprintf(f, "%d\n", bspeed); fclose(f); }
	dirty = 1;
}
// in an audiobook, next / previous jump 30 seconds
static void book_seek(double delta) {
	if (state == 0) return;
	double p = curpos() + delta;
	if (dur > 0 && p > dur - 2) p = dur - 2;
	if (p < 0) p = 0;
	int was_playing = (state == 1);
	kill_child();
	pos_acc = p; mark();
	if (was_playing) spawn_track(queue[order[cur]], (int)p);
	book_save();
	dirty = 1;
}
static void do_next(int auto_end) {
	if (book_mode && !auto_end) { book_seek(30); return; }
	if (qn == 0) return;
	if (auto_end && repeat == 2) { go(cur); return; }
	int n = cur + 1;
	if (n >= qn) {
		if (repeat == 1 || !auto_end) { if (shuffle) make_order(0); n = 0; }
		else { kill_child(); state = 0; pos_acc = 0; cur = 0; write_status(); return; }
	}
	go(n);
}
static void do_prev(void) {
	if (book_mode) { book_seek(-30); return; }
	if (qn == 0) return;
	if (curpos() > 3) { go0(cur); return; }
	go(cur > 0 ? cur - 1 : qn - 1);
}

static int cmpstr(const void *a, const void *b) { return strcasecmp(*(char **)a, *(char **)b); }
static int is_audio(const char *n) {
	const char *d = strrchr(n, '.'); if (!d) return 0; d++;
	const char *ex[] = { "mp3", "flac", "ogg", "opus", "wav", "m4a", "m4b", "aac", "wma", "ape", "mka", "wv", NULL };
	for (int i = 0; ex[i]; i++) if (!strcasecmp(d, ex[i])) return 1;
	return 0;
}
static void push(const char *p) {
	if (qn >= MAXQ) return;
	queue = realloc(queue, sizeof(char *) * (qn + 1));
	queue[qn++] = strdup(p);
}
static void add_path(const char *path) {
	struct stat st; if (stat(path, &st)) return;
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(path); if (!d) return;
		char **names = NULL; int nn = 0; struct dirent *e;
		while ((e = readdir(d))) {
			if (e->d_name[0] == '.') continue;
			names = realloc(names, sizeof(char *) * (nn + 1)); names[nn++] = strdup(e->d_name);
		}
		closedir(d);
		qsort(names, nn, sizeof(char *), cmpstr);
		for (int i = 0; i < nn; i++) {
			char full[1024]; snprintf(full, sizeof full, "%s/%s", path, names[i]);
			add_path(full); free(names[i]);
		}
		free(names);
	} else if (is_audio(path)) push(path);
}

/* ---------------- lista de canciones por archivo (addlist/removelist) ---------------- */
static char **readlist(int *n) {
	char **v = NULL; *n = 0;
	FILE *f = fopen(LIST_PATH, "r"); if (!f) return NULL;
	char ln[1100];
	while (fgets(ln, sizeof ln, f)) { trim(ln); if (!ln[0]) continue; v = realloc(v, sizeof(char *) * (*n + 1)); v[(*n)++] = strdup(ln); }
	fclose(f);
	return v;
}
static int in_list(char **v, int n, const char *p) { for (int i = 0; i < n; i++) if (!strcmp(v[i], p)) return 1; return 0; }
static int in_queue(const char *p) { for (int i = 0; i < qn; i++) if (!strcmp(queue[i], p)) return 1; return 0; }

static void do_addlist(void) {
	int n; char **v = readlist(&n); int was = qn;
	for (int i = 0; i < n; i++) { if (!in_queue(v[i])) push(v[i]); free(v[i]); }
	free(v);
	if (qn != was) { make_order(1); save_queue(); if (cur < 0) cur = 0; }
}
static void do_removelist(void) {
	int n; char **v = readlist(&n);
	int curtrack = (cur >= 0 && order) ? order[cur] : -1;
	const char *curpath = curtrack >= 0 ? queue[curtrack] : NULL;
	int stop_cur = curpath && in_list(v, n, curpath);
	char *keep_cur = (curpath && !stop_cur) ? strdup(curpath) : NULL;
	int j = 0;
	for (int i = 0; i < qn; i++) { if (in_list(v, n, queue[i])) free(queue[i]); else queue[j++] = queue[i]; }
	qn = j;
	for (int i = 0; i < n; i++) free(v[i]);
	free(v);
	if (stop_cur) { book_save(); kill_child(); state = 0; pos_acc = 0; artist[0] = album[0] = title[0] = 0; has_cover = 0; dur = 0; }
	make_order(0);
	cur = -1;
	if (keep_cur) { for (int i = 0; i < qn; i++) if (!strcmp(queue[order[i]], keep_cur)) { cur = i; break; } free(keep_cur); }
	if (cur < 0 && qn) cur = 0;
	save_queue();
}
static void enter_book_mode(const char *p) {
	if (!book_mode) {
		mq_queue = queue; mq_qn = qn; mq_order = order; mq_cur = cur;
		queue = NULL; qn = 0; order = NULL; cur = -1;
		book_mode = 1;
	} else {
		for (int i = 0; i < qn; i++) free(queue[i]);
		qn = 0; cur = -1;
	}
	push(p); make_order(0);
}
// back to the music queue; whatever book was playing is stopped (its position is already saved)
static void leave_book_mode(void) {
	if (!book_mode) return;
	book_save(); kill_child(); state = 0; pos_acc = 0;
	for (int i = 0; i < qn; i++) free(queue[i]);
	free(queue); free(order);
	queue = mq_queue; qn = mq_qn; order = mq_order; cur = mq_cur;
	mq_queue = NULL; mq_qn = 0; mq_order = NULL; mq_cur = -1;
	book_mode = 0;
	playing_path[0] = 0; artist[0] = album[0] = title[0] = 0; has_cover = 0; dur = 0;
	chap_cnt = 0;
	if (qn && cur < 0) cur = 0;
}
static void do_playpath(const char *p) {
	if (is_book(p)) { enter_book_mode(p); go(0); return; }
	leave_book_mode();
	if (!in_queue(p)) { push(p); make_order(1); save_queue(); }
	for (int t = 0; t < qn; t++) if (!strcmp(queue[t], p)) { for (int i = 0; i < qn; i++) if (order[i] == t) { go(i); break; } break; }
}

/* ---------------- escaneo de la libreria (artista / album / pista) ---------------- */
typedef struct { char *path, *artist, *album, *title; int track, disc; long mtime, size; } LibE;
static pid_t scan_pid = 0;

static int lcmp_path(const void *a, const void *b) { return strcmp(((LibE *)a)->path, ((LibE *)b)->path); }
static int lcmp_sort(const void *a, const void *b) {
	const LibE *x = a, *y = b; int r;
	if ((r = strcasecmp(x->artist, y->artist))) return r;
	if ((r = strcasecmp(x->album, y->album))) return r;
	if (x->disc != y->disc) return x->disc - y->disc;
	if (x->track != y->track) return x->track - y->track;
	return strcasecmp(x->title, y->title);
}
static void clean(char *s) { for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' '; }

static void scan_walk(const char *path, char ***files, int *n) {
	DIR *d = opendir(path); if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char full[1024]; snprintf(full, sizeof full, "%s/%s", path, e->d_name);
		struct stat st; if (stat(full, &st)) continue;
		if (S_ISDIR(st.st_mode)) scan_walk(full, files, n);
		else if (is_audio(full)) { *files = realloc(*files, sizeof(char *) * (*n + 1)); (*files)[(*n)++] = strdup(full); }
	}
	closedir(d);
}

static void scan_child(void) {
	nice(10);
	char lpath[640]; snprintf(lpath, sizeof lpath, "%s/music/library.txt", userdir);
	// cache anterior
	LibE *old = NULL; int on = 0;
	FILE *f = fopen(lpath, "r");
	if (f) {
		char ln[2600];
		while (fgets(ln, sizeof ln, f)) {
			trim(ln);
			char *fld[8]; int k = 0; char *p = ln;
			while (k < 8) { fld[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
			if (k < 8) continue;
			old = realloc(old, sizeof(LibE) * (on + 1));
			LibE *e = &old[on++];
			e->path = strdup(fld[0]); e->artist = strdup(fld[1]); e->album = strdup(fld[2]); e->track = atoi(fld[3]); e->disc = atoi(fld[4]);
			e->title = strdup(fld[5]); e->mtime = atol(fld[6]); e->size = atol(fld[7]);
		}
		fclose(f);
		qsort(old, on, sizeof(LibE), lcmp_path);
	}
	char **files = NULL; int fn = 0;
	char root[640]; snprintf(root, sizeof root, "%s", getenv("MUSIC_ROOT") ? getenv("MUSIC_ROOT") : "/storage/roms/Music");
	scan_walk(root, &files, &fn);
	LibE *out = malloc(sizeof(LibE) * (fn ? fn : 1)); int outn = 0;
	for (int i = 0; i < fn; i++) {
		if (i % 5 == 0) { FILE *pf = fopen(SCAN_PATH, "w"); if (pf) { fprintf(pf, "%d %d\n", i, fn); fclose(pf); } }
		struct stat st; if (stat(files[i], &st)) continue;
		LibE key = { files[i] };
		LibE *hit = old ? bsearch(&key, old, on, sizeof(LibE), lcmp_path) : NULL;
		LibE *e = &out[outn];
		if (hit && hit->mtime == st.st_mtime && hit->size == st.st_size) {
			e->path = strdup(hit->path); e->artist = strdup(hit->artist); e->album = strdup(hit->album); e->title = strdup(hit->title);
			e->track = hit->track; e->disc = hit->disc;
		} else {
			char ar[256] = "", aa[256] = "", al[256] = "", ti[256] = "";
			int tr = 0, di = 0;
			char q[1100], cmd[2400]; sq(files[i], q, sizeof q);
			snprintf(cmd, sizeof cmd, "%s/ffprobe -v quiet -show_entries format_tags=artist,album_artist,album,title,track,disc -of default=nw=1 %s 2>/dev/null", bindir, q);
			FILE *p = popen(cmd, "r");
			if (p) {
				char ln[600];
				while (fgets(ln, sizeof ln, p)) {
					trim(ln);
					if (!strncasecmp(ln, "TAG:artist=", 11)) snprintf(ar, sizeof ar, "%s", ln + 11);
					else if (!strncasecmp(ln, "TAG:album_artist=", 17)) snprintf(aa, sizeof aa, "%s", ln + 17);
					else if (!strncasecmp(ln, "TAG:album=", 10)) snprintf(al, sizeof al, "%s", ln + 10);
					else if (!strncasecmp(ln, "TAG:title=", 10)) snprintf(ti, sizeof ti, "%s", ln + 10);
					else if (!strncasecmp(ln, "TAG:track=", 10)) tr = atoi(ln + 10);
					else if (!strncasecmp(ln, "TAG:disc=", 9)) di = atoi(ln + 9);
				}
				pclose(p);
			}
			if (!ti[0]) {
				const char *b = strrchr(files[i], '/'); b = b ? b + 1 : files[i];
				snprintf(ti, sizeof ti, "%s", b); char *dd = strrchr(ti, '.'); if (dd) *dd = 0;
			}
			const char *art = aa[0] ? aa : ar[0] ? ar : "Unknown Artist";
			clean(ti); clean(al); clean(ar); clean(aa);
			e->path = strdup(files[i]); e->artist = strdup(art); e->album = strdup(al[0] ? al : "Unknown Album"); e->title = strdup(ti);
			e->track = tr; e->disc = di;
		}
		e->mtime = st.st_mtime; e->size = st.st_size;
		outn++;
	}
	qsort(out, outn, sizeof(LibE), lcmp_sort);
	char tmp[660]; snprintf(tmp, sizeof tmp, "%s.tmp", lpath);
	f = fopen(tmp, "w");
	if (f) {
		for (int i = 0; i < outn; i++)
			fprintf(f, "%s\t%s\t%s\t%d\t%d\t%s\t%ld\t%ld\n", out[i].path, out[i].artist, out[i].album, out[i].track, out[i].disc, out[i].title, out[i].mtime, out[i].size);
		fclose(f); rename(tmp, lpath);
	}
	unlink(SCAN_PATH);
	_exit(0);
}
/* ---------------- audiobooks: book name, author and chapter of each file, for the list of the Player ---------------- */
typedef struct { char *path, *book, *author, *chapter; long mtime, size; int dur; } BookM;
static pid_t bscan_pid = 0;
static int bm_cmp(const void *a, const void *b) { return strcmp(((BookM *)a)->path, ((BookM *)b)->path); }
static void bscan_child(void) {
	nice(10);
	char mpath[640]; snprintf(mpath, sizeof mpath, "%s/music/audiobooks_meta.txt", userdir);
	BookM *old = NULL; int on = 0;
	FILE *f = fopen(mpath, "r");
	if (f) {
		char ln[2600];
		while (fgets(ln, sizeof ln, f)) {
			trim(ln);
			char *fld[7]; int k = 0; char *p = ln;
			while (k < 7) { fld[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
			if (k < 7) continue;
			old = realloc(old, sizeof(BookM) * (on + 1));
			BookM *e = &old[on++];
			e->path = strdup(fld[0]); e->mtime = atol(fld[1]); e->size = atol(fld[2]);
			e->book = strdup(fld[3]); e->author = strdup(fld[4]); e->chapter = strdup(fld[5]); e->dur = atoi(fld[6]);
		}
		fclose(f);
		qsort(old, on, sizeof(BookM), bm_cmp);
	}
	char **files = NULL; int fn = 0;
	scan_walk(books_root, &files, &fn);
	char tmp[660]; snprintf(tmp, sizeof tmp, "%s.tmp", mpath);
	FILE *o = fopen(tmp, "w");
	for (int i = 0; i < fn && o; i++) {
		struct stat st; if (stat(files[i], &st)) continue;
		BookM key = { files[i] };
		BookM *hit = old ? bsearch(&key, old, on, sizeof(BookM), bm_cmp) : NULL;
		if (hit && hit->mtime == st.st_mtime && hit->size == st.st_size)
			fprintf(o, "%s\t%ld\t%ld\t%s\t%s\t%s\t%d\n", hit->path, hit->mtime, hit->size, hit->book, hit->author, hit->chapter, hit->dur);
		else {
			Tg tg; double dr = probe_tags(files[i], &tg);
			char bk[256], au[256], ch[256];
			book_fields(&tg, files[i], bk, au, ch);
			clean(bk); clean(au); clean(ch);
			fprintf(o, "%s\t%ld\t%ld\t%s\t%s\t%s\t%d\n", files[i], (long)st.st_mtime, (long)st.st_size, bk, au, ch, (int)dr);
		}
		if (i % 4 == 3) { fflush(o); }
	}
	if (o) { fclose(o); rename(tmp, mpath); }
	_exit(0);
}
static void start_bscan(void) {
	if (bscan_pid > 0) return;
	pid_t p = fork();
	if (p == 0) { signal(SIGTERM, SIG_DFL); bscan_child(); _exit(0); }
	bscan_pid = p;
}
static void start_scan(void) {
	if (scan_pid > 0) return;
	pid_t p = fork();
	if (p == 0) { signal(SIGTERM, SIG_DFL); scan_child(); _exit(0); }
	scan_pid = p;
	FILE *pf = fopen(SCAN_PATH, "w"); if (pf) { fprintf(pf, "0 1\n"); fclose(pf); }
}

static void handle(char *ln) {
	trim(ln);
	char *arg = strchr(ln, ' '); if (arg) *arg++ = 0;
	if (!strcmp(ln, "toggle")) {
		if (state == 1) do_pause();
		else if (state == 2) do_resume();
		else if (qn) { if (cur < 0) cur = 0; go(cur); }
	} else if (!strcmp(ln, "play")) {
		if (state == 2) do_resume(); else if (state == 0 && qn) { if (cur < 0) cur = 0; go(cur); }
	} else if (!strcmp(ln, "pause")) do_pause();
	 else if (!strcmp(ln, "stop")) { book_save(); kill_child(); state = 0; pos_acc = 0; }
	else if (!strcmp(ln, "next")) do_next(0);
	else if (!strcmp(ln, "prev")) do_prev();
	else if (!strcmp(ln, "shuffle")) { shuffle = !shuffle; make_order(1); if (cur < 0 && qn) cur = 0; }
	else if (!strcmp(ln, "repeat")) repeat = (repeat + 1) % 3;
	else if (!strcmp(ln, "add") && arg) {
		int bm = book_mode; if (bm) { qswap(); book_mode = 0; }   // adding to the queue does not touch an audiobook that is playing
		int was = qn; add_path(arg); if (qn != was) { make_order(1); save_queue(); if (cur < 0) cur = 0; }
		if (bm) { book_mode = 1; qswap(); }
	}
	else if (!strcmp(ln, "addplay") && arg) { // add and start the first new track
		leave_book_mode();
		int was = qn; add_path(arg);
		if (qn != was) {
			make_order(0);
			save_queue();
			for (int i = 0; i < qn; i++) if (order[i] == was) { go(i); break; }
		}
	}
	else if (!strcmp(ln, "playidx") && arg) { leave_book_mode(); int t = atoi(arg); for (int i = 0; i < qn; i++) if (order[i] == t) { go(i); break; } }
	else if (!strcmp(ln, "remove") && arg) {
		leave_book_mode();
		int t = atoi(arg);
		if (t >= 0 && t < qn) {
			int curtrack = (cur >= 0) ? order[cur] : -1;
			if (t == curtrack) { book_save(); kill_child(); state = 0; pos_acc = 0; curtrack = -1; }
			free(queue[t]); memmove(queue + t, queue + t + 1, sizeof(char *) * (qn - t - 1)); qn--;
			if (curtrack > t) curtrack--;
			make_order(0);
			cur = -1; if (curtrack >= 0) for (int i = 0; i < qn; i++) if (order[i] == curtrack) { cur = i; break; }
			if (cur < 0 && qn) cur = 0;
			save_queue();
		}
	}
	else if (!strcmp(ln, "clear")) { leave_book_mode(); book_save(); kill_child(); state = 0; pos_acc = 0; for (int i = 0; i < qn; i++) free(queue[i]); qn = 0; cur = -1; make_order(0); save_queue(); artist[0] = album[0] = title[0] = 0; has_cover = 0; dur = 0; }
	else if (!strcmp(ln, "addlist")) {
		int bm = book_mode; if (bm) { qswap(); book_mode = 0; }
		do_addlist();
		if (bm) { book_mode = 1; qswap(); }
	}
	else if (!strcmp(ln, "removelist")) { leave_book_mode(); do_removelist(); }
	else if (!strcmp(ln, "playpath") && arg) do_playpath(arg);
	else if (!strcmp(ln, "scan")) start_scan();
	else if (!strcmp(ln, "scanbooks")) start_bscan();
	else if (!strcmp(ln, "speed")) next_speed();
	else if (!strcmp(ln, "forget") && arg) bpos_del(arg);
	else if (!strcmp(ln, "quit")) { book_save(); kill_child(); unlink(PLAYING_FLAG); unlink(ACTIVE_FLAG); unlink(PID_PATH); exit(0); }
	dirty = 1;
}

static void on_term(int s) { (void)s; got_term = 1; }


// ---- visualizer: "musicd --tee <delay_ms>" copies raw PCM (s16le, stereo, 44.1 kHz) from stdin to stdout and
// publishes a 24 band spectrum (30 times per second) in /tmp/musicd.vis. No libm: own sine / sqrt / log2.
#define VIS_PATH "/tmp/musicd.vis"
#define VIS_N 1024
#define VIS_B 24
static float vsin(float x) {
	const float PI = 3.14159265f;
	while (x > PI) x -= 2 * PI;
	while (x < -PI) x += 2 * PI;
	if (x > PI / 2) x = PI - x;
	if (x < -PI / 2) x = -PI - x;
	float x2 = x * x;
	return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72))));
}
static float vlog2(float v) { // fast approximation, v > 0
	union { float f; unsigned int i; } u = { v };
	float e = (float)((int)((u.i >> 23) & 255) - 127);
	u.i = (u.i & 0x7fffff) | 0x3f800000;
	return e + (u.f - 1.0f) * 1.2f - (u.f - 1.0f) * (u.f - 1.0f) * 0.2f;
}
static void vfft(float *re, float *im, const float *cs, const float *sn) {
	for (int i = 1, j = 0; i < VIS_N; i++) {
		int bit = VIS_N >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) { float t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
	}
	for (int len = 2; len <= VIS_N; len <<= 1) {
		int step = VIS_N / len;
		for (int i = 0; i < VIS_N; i += len)
			for (int k = 0; k < len / 2; k++) {
				float wr = cs[k * step], wi = -sn[k * step];
				float xr = re[i + k + len / 2] * wr - im[i + k + len / 2] * wi;
				float xi = re[i + k + len / 2] * wi + im[i + k + len / 2] * wr;
				re[i + k + len / 2] = re[i + k] - xr; im[i + k + len / 2] = im[i + k] - xi;
				re[i + k] += xr; im[i + k] += xi;
			}
	}
}
typedef struct { double ts; unsigned char b[VIS_B]; } VisFrame;
static int tee_main(int argc, char **argv) {
	int delay = argc > 2 ? atoi(argv[2]) : 900;
	static float re[VIS_N], im[VIS_N], win[VIS_N], cs[VIS_N / 2], sn[VIS_N / 2];
	static float ring[VIS_N];
	static VisFrame q[64];
	int qh = 0, qt = 0, rpos = 0, since = 0, edge[VIS_B + 1];
	for (int i = 0; i < VIS_N; i++) win[i] = 0.5f - 0.5f * vsin(2 * 3.14159265f * i / VIS_N + 3.14159265f / 2); // Hann
	for (int k = 0; k < VIS_N / 2; k++) { float a = 2 * 3.14159265f * k / VIS_N; sn[k] = vsin(a); cs[k] = vsin(a + 3.14159265f / 2); }
	{ float e = 1.0f; for (int i = 0; i <= VIS_B; i++) { edge[i] = (int)(e + 0.5f); if (i > 0 && edge[i] <= edge[i - 1]) edge[i] = edge[i - 1] + 1; e *= 1.2733f; if (e < edge[i] + 1) e = edge[i] + 1; } }
	int fd = open(VIS_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	unsigned char buf[4100]; int carry = 0;
	for (;;) {
		ssize_t n = read(0, buf + carry, 4096);
		if (n <= 0) break;
		n += carry;
		int use = (int)(n & ~3); carry = (int)n - use;
		for (int off = 0; off < use; ) { ssize_t w = write(1, buf + off, use - off); if (w <= 0) goto done; off += (int)w; }
		struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
		double now = ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
		for (int i = 0; i < use; i += 4) {
			short l, r; memcpy(&l, buf + i, 2); memcpy(&r, buf + i + 2, 2);
			ring[rpos] = ((float)l + (float)r) / 65536.0f; rpos = (rpos + 1) % VIS_N;
			if (++since >= 1470) { // 30 frames per second
				since = 0;
				for (int k = 0; k < VIS_N; k++) { re[k] = ring[(rpos + k) % VIS_N] * win[k]; im[k] = 0; }
				vfft(re, im, cs, sn);
				VisFrame *f = &q[qt % 64]; f->ts = now; qt++;
				if (qt - qh > 64) qh = qt - 64;
				for (int b = 0; b < VIS_B; b++) {
					float m = 0;
					for (int k = edge[b]; k < edge[b + 1] && k < VIS_N / 2; k++) {
						float a = re[k] < 0 ? -re[k] : re[k], c = im[k] < 0 ? -im[k] : im[k];
						float mg = (a > c ? a : c) + 0.4f * (a > c ? c : a);
						if (mg > m) m = mg;
					}
					float db = m > 0.0001f ? 6.02f * vlog2(m / 256.0f) : -99.0f; // 0 dB = full scale sine
					float lv = (db + 52.0f + 0.55f * b) / 52.0f;                   // slight tilt so the high bands show up
					if (lv < 0) lv = 0; if (lv > 1) lv = 1;
					f->b[b] = (unsigned char)(lv * 255.0f);
				}
			}
		}
		while (qh < qt && now - q[qh % 64].ts >= delay) { if (fd >= 0) pwrite(fd, q[qh % 64].b, VIS_B, 0); qh++; }
		if (carry) memmove(buf, buf + use, carry);
	}
done:
	unlink(VIS_PATH);
	return 0;
}

int main(int argc, char **argv) {
	if (argc >= 2 && !strcmp(argv[1], "--tee")) return tee_main(argc, argv);
	if (argc < 3) return 1;
	snprintf(userdir, sizeof userdir, "%s", argv[1]);
	snprintf(bindir, sizeof bindir, "%s", argv[2]);
	// already running?
	FILE *pf = fopen(PID_PATH, "r");
	if (pf) { int p = 0; if (fscanf(pf, "%d", &p) == 1 && p > 1 && kill(p, 0) == 0) { fclose(pf); return 0; } fclose(pf); }
	if (fork() > 0) return 0;
	setsid();
	signal(SIGTERM, on_term); signal(SIGINT, on_term); signal(SIGPIPE, SIG_IGN);
	pf = fopen(PID_PATH, "w"); if (pf) { fprintf(pf, "%d\n", getpid()); fclose(pf); }
	// pin to a single (last) core; children inherit it
	long nc = sysconf(_SC_NPROCESSORS_ONLN);
	if (nc > 1) { cpu_set_t set; CPU_ZERO(&set); CPU_SET(nc - 1, &set); sched_setaffinity(0, sizeof set, &set); }
	srand(time(NULL) ^ getpid());
	unlink(SCAN_PATH);
	char dir[600]; snprintf(dir, sizeof dir, "%s/music", userdir); mkdir(dir, 0755);
	snprintf(qfile, sizeof qfile, "%s/queue.txt", dir);
	snprintf(sfile, sizeof sfile, "%s/settings.txt", dir);
	snprintf(books_root, sizeof books_root, "%s", getenv("AUDIOBOOKS_ROOT") ? getenv("AUDIOBOOKS_ROOT") : BOOKS_DEFAULT);
	snprintf(posfile, sizeof posfile, "%s/audiobooks.txt", dir);
	snprintf(lastfile, sizeof lastfile, "%s/last_book.txt", dir);
	snprintf(speedfile, sizeof speedfile, "%s/book_speed.txt", dir);
	{ ssize_t sl = readlink("/proc/self/exe", selfpath, sizeof selfpath - 1); selfpath[sl > 0 ? sl : 0] = 0; if (sl <= 0) snprintf(selfpath, sizeof selfpath, "%s/musicd.elf", bindir); }
	{ char vf[700]; snprintf(vf, sizeof vf, "%s/vis_delay_ms.txt", dir); FILE *vp = fopen(vf, "r"); int vv = 0; if (vp) { if (fscanf(vp, "%d", &vv) == 1 && vv >= 0 && vv <= 3000) vis_delay = vv; fclose(vp); } }
	{ FILE *sf = fopen(speedfile, "r"); int sv = 0; if (sf) { if (fscanf(sf, "%d", &sv) == 1 && (sv == 50 || sv == 100 || sv == 150 || sv == 200)) bspeed = sv; fclose(sf); } }
	bload();
	// load persisted queue / settings
	FILE *f = fopen(qfile, "r");
	if (f) { char ln[1100]; while (fgets(ln, sizeof ln, f)) { trim(ln); if (ln[0]) push(ln); } fclose(f); }
	f = fopen(sfile, "r"); if (f) { if (fscanf(f, "%d %d", &shuffle, &repeat) != 2) { shuffle = repeat = 0; } fclose(f); }
	{ // audiobooks never belong to the queue (older versions saved them there)
		int j = 0;
		for (int i = 0; i < qn; i++) { if (is_book(queue[i])) free(queue[i]); else queue[j++] = queue[i]; }
		if (j != qn) { qn = j; save_queue(); }
	}
	make_order(0); if (qn) cur = 0;
	{ // after a reboot "play" continues the last audiobook (its position is restored by start_track)
		FILE *lf = fopen(lastfile, "r");
		if (lf) {
			char lp[1100] = "";
			if (fgets(lp, sizeof lp, lf)) { trim(lp); if (lp[0] && is_book(lp) && access(lp, F_OK) == 0) { enter_book_mode(lp); cur = 0; } }
			fclose(lf);
		}
	}
	mkfifo(FIFO_PATH, 0666); chmod(FIFO_PATH, 0666);
	int fd = open(FIFO_PATH, O_RDWR | O_NONBLOCK);
	char buf[4096]; int bl = 0; int last_sh = shuffle, last_rp = repeat; double last_w = 0;
	write_status();
	for (;;) {
		fd_set rs; FD_ZERO(&rs); FD_SET(fd, &rs);
		struct timeval tv = { 0, 250000 };
		if (select(fd + 1, &rs, NULL, NULL, &tv) > 0) {
			int n = read(fd, buf + bl, sizeof buf - bl - 1);
			if (n > 0) {
				bl += n; buf[bl] = 0;
				char *s = buf, *nl;
				while ((nl = strchr(s, '\n'))) { *nl = 0; handle(s); s = nl + 1; }
				bl = strlen(s); memmove(buf, s, bl);
			}
		}
		if (got_term) { book_save(); kill_child(); unlink(ACTIVE_FLAG); unlink(PLAYING_FLAG); unlink(PID_PATH); _exit(0); }
		if (scan_pid > 0 && waitpid(scan_pid, NULL, WNOHANG) == scan_pid) scan_pid = 0;
		if (bscan_pid > 0 && waitpid(bscan_pid, NULL, WNOHANG) == bscan_pid) bscan_pid = 0;
		if (child > 0 && state == 1) {
			int st; pid_t r = waitpid(child, &st, WNOHANG);
			if (r == child) { child = 0; book_finish(); do_next(1); dirty = 1; }
		}
		if (shuffle != last_sh || repeat != last_rp) {
			last_sh = shuffle; last_rp = repeat;
			f = fopen(sfile, "w"); if (f) { fprintf(f, "%d %d\n", shuffle, repeat); fclose(f); }
		}
		double n = nowsec();
		if (state == 1 && playing_path[0] && n - last_book_save >= 5.0) book_save();
		if (dirty || (state == 1 && n - last_w >= 1.0)) { write_status(); last_w = n; dirty = 0; }
	}
}
