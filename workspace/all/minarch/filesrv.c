// filesrv: servidor HTTP minimo para administrar archivos de la consola desde el navegador.
// Uso: filesrv <puerto> <carpeta raiz>
// Endpoints: / (interfaz), /api/list, /api/get, /api/upload, /api/mkdir, /api/rm, /api/mv

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <pthread.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <ftw.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define MAX_HEADER 16384
#define MAX_CONN 16

static char root[PATH_MAX];
static char ra_cfg[PATH_MAX]; // ruta de ra.cfg (tercer argumento); vacio = funcion desactivada
static size_t root_len;
static int active_conns;
static pthread_mutex_t conn_mx = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
	int fd;
	char method[8];
	char path[PATH_MAX];   // ruta URL sin query
	char query[PATH_MAX];
	long long content_length;
	char* body_start;      // bytes del cuerpo ya leidos junto a las cabeceras
	size_t body_have;
} Req;

// ---------- utilidades ----------

static int send_all(int fd, const void* buf, size_t n) {
	const char* p = (const char*)buf;
	while (n > 0) {
		ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
		if (w < 0) { if (errno == EINTR) continue; return -1; }
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static void send_head(int fd, int code, const char* status, const char* ctype, long long len, const char* extra) {
	char h[1024];
	int n = snprintf(h, sizeof(h),
		"HTTP/1.1 %d %s\r\nContent-Type: %s\r\nConnection: close\r\nCache-Control: no-store\r\n%s",
		code, status, ctype, extra ? extra : "");
	if (len >= 0) n += snprintf(h + n, sizeof(h) - n, "Content-Length: %lld\r\n", len);
	n += snprintf(h + n, sizeof(h) - n, "\r\n");
	send_all(fd, h, (size_t)n);
}

static void json_error(int fd, int code, const char* status, const char* msg) {
	char b[300];
	int n = snprintf(b, sizeof(b), "{\"error\":\"%s\"}", msg);
	send_head(fd, code, status, "application/json", n, NULL);
	send_all(fd, b, (size_t)n);
}

static void json_ok(int fd) {
	const char* b = "{\"ok\":true}";
	send_head(fd, 200, "OK", "application/json", (long long)strlen(b), NULL);
	send_all(fd, b, strlen(b));
}

static int hexv(int c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static void url_decode(const char* in, size_t inlen, char* out, size_t cap) {
	size_t o = 0, i;
	for (i = 0; i < inlen && o + 1 < cap; i++) {
		if (in[i] == '%' && i + 2 < inlen + 0 && hexv(in[i + 1]) >= 0 && hexv(in[i + 2]) >= 0) {
			out[o++] = (char)(hexv(in[i + 1]) * 16 + hexv(in[i + 2]));
			i += 2;
		}
		else if (in[i] == '+') out[o++] = ' ';
		else out[o++] = in[i];
	}
	out[o] = 0;
}

static int query_get(const char* q, const char* key, char* out, size_t cap) {
	size_t kl = strlen(key);
	const char* p = q;
	out[0] = 0;
	while (*p) {
		const char* amp = strchr(p, '&');
		size_t seg = amp ? (size_t)(amp - p) : strlen(p);
		if (seg > kl && !strncmp(p, key, kl) && p[kl] == '=') {
			url_decode(p + kl + 1, seg - kl - 1, out, cap);
			return 1;
		}
		if (!amp) break;
		p = amp + 1;
	}
	return 0;
}

static void json_escape(const char* s, char* out, size_t cap) {
	size_t o = 0;
	for (; *s && o + 7 < cap; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
		else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
		else out[o++] = (char)c;
	}
	out[o] = 0;
}

// ---------- rutas seguras ----------

// Convierte una ruta relativa (de la URL) en una ruta absoluta dentro de root.
// mode: 0 = debe existir, 1 = el padre debe existir (para crear)
static int split_path(const char* abs, char c[6][256]);
static int resolve(const char* rel, char* out, int mode) {
	char joined[PATH_MAX];
	char real[PATH_MAX];
	char tmp[PATH_MAX];
	const char* p = rel;
	while (*p == '/') p++;
	if (strstr(p, "..") && (!strcmp(p, "..") || strstr(p, "../") || strstr(p, "/.."))) return -1;
	if (strchr(p, '\0') - p > PATH_MAX - (long)root_len - 8) return -1;
	{
		const char* q = p;
		while (*q) {
			if (*q == '.' && (q == p || q[-1] == '/')) return -1;
			q++;
		}
	}
	snprintf(joined, sizeof(joined), "%s%s%s", root, *p ? "/" : "", p);

	if (mode == 0) {
		if (!realpath(joined, real)) return -1;
	}
	else {
		char* slash;
		char* name;
		snprintf(tmp, sizeof(tmp), "%s", joined);
		slash = strrchr(tmp, '/');
		if (!slash) return -1;
		name = slash + 1;
		*slash = 0;
		if (!realpath(tmp, real)) return -1;
		if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return -1;
		if (strlen(real) + strlen(name) + 2 > PATH_MAX) return -1;
		strcat(real, "/");
		strcat(real, name);
	}
	if (strncmp(real, root, root_len) != 0) return -1;
	if (real[root_len] != 0 && real[root_len] != '/') return -1;
	{
		char c[6][256];
		int n = split_path(real, c);
		if (n >= 2 && (!strcmp(c[0], "Emus") || !strcmp(c[0], "Tools")) && strcmp(c[1], "rgb30")) return -1;
	}
	snprintf(out, PATH_MAX, "%s", real);
	return 0;
}

#define OP_CREATE 0
#define OP_DELETE 1
#define OP_RENAME 2

static int split_path(const char* abs, char c[6][256]) {
	const char* r = abs + root_len;
	int n = 0;
	while (*r) {
		size_t l;
		while (*r == '/') r++;
		if (!*r) break;
		l = strcspn(r, "/");
		if (n < 6) {
			size_t k = l > 255 ? 255 : l;
			memcpy(c[n], r, k);
			c[n][k] = 0;
		}
		n++;
		r += l;
	}
	return n;
}

static int is_special(const char* n) {
	return !strcmp(n, "Roms") || !strcmp(n, "Saves") || !strcmp(n, "Tools") || !strcmp(n, "Emus") || !strcmp(n, "Bios");
}

static int is_default_pak(const char* n) {
	return !strcmp(n, "Clock.pak") || !strcmp(n, "Files.pak") || !strcmp(n, "Input.pak");
}

// Reglas de la carpeta Home:
//  - Home: se puede crear, subir, renombrar y borrar, salvo Roms, Saves, Tools, Emus y Bios.
//  - Roms: se pueden crear y renombrar carpetas de sistema (no borrar); dentro de cada una todo esta permitido.
//  - Saves: las carpetas son fijas; dentro solo se suben y borran archivos.
//  - Tools: dentro de la carpeta de plataforma se puede crear carpetas, renombrar y borrar, salvo Clock, Files e Input.
//  - Bios: las carpetas son fijas; se pueden subir y borrar archivos.
//  - Emus: dentro de la carpeta de plataforma se pueden crear, renombrar y borrar carpetas completas; no archivos sueltos.
static int perm(const char* abs, int op, int is_dir) {
	char c[6][256];
	int n = split_path(abs, c);
	if (n == 0) return 0;
	if (!is_special(c[0])) return 1;
	if (n == 1) return 0;
	if (!strcmp(c[0], "Roms")) {
		// carpetas de sistema: se pueden crear y renombrar, pero no borrar ni llenar de archivos sueltos
		if (n == 2) return is_dir && (op == OP_CREATE || op == OP_RENAME);
		return 1;
	}
	if (!strcmp(c[0], "Saves")) {
		if (n == 2 || op == OP_RENAME) return 0;
		return !is_dir;
	}
	if (!strcmp(c[0], "Tools") || !strcmp(c[0], "Emus")) {
		if (n == 2) return 0;
		if (!strcmp(c[0], "Tools") && is_default_pak(c[2])) return 0;
		// en el primer nivel solo se agregan carpetas completas (.pak), no archivos sueltos
		if (n == 3 && op == OP_CREATE) return is_dir;
		return 1;
	}
	if (!strcmp(c[0], "Bios")) return n == 2 ? !is_dir : 1;
	return 0;
}

static int sel_all(const struct dirent* d);
static int path_is_dir(const char* abs) {
	struct stat sb;
	return stat(abs, &sb) == 0 && S_ISDIR(sb.st_mode);
}


// ---------- indice de todos los archivos (el navegador lo descarga una vez y navega sin pedir nada mas) ----------
// Formato: una linea por elemento: <D|F>\t<flags>\t<ruta relativa>\n ; flags: 1 renombrar, 2 borrar, 4 subir aqui, 8 crear carpeta aqui.
// La primera linea (ruta vacia) es la carpeta raiz.
static char* idx_buf = NULL;
static size_t idx_len = 0, idx_cap = 0;
static int idx_dirty = 1;
static pthread_mutex_t idx_mx = PTHREAD_MUTEX_INITIALIZER;
static char* nb_buf = NULL;
static size_t nb_len = 0, nb_cap = 0;

static void nb_add(const char* s, size_t n) {
	if (nb_len + n + 1 > nb_cap) {
		size_t nc = nb_cap ? nb_cap * 2 : 1 << 20;
		while (nc < nb_len + n + 1) nc *= 2;
		char* p = (char*)realloc(nb_buf, nc);
		if (!p) return;
		nb_buf = p; nb_cap = nc;
	}
	memcpy(nb_buf + nb_len, s, n);
	nb_len += n;
	nb_buf[nb_len] = 0;
}

// enlaces duros ya vistos (para no repetir un mismo archivo en la busqueda)
#define IDX_SEEN_MAX 4096
static dev_t idx_seen_dev[IDX_SEEN_MAX];
static ino_t idx_seen_ino[IDX_SEEN_MAX];
static int idx_seen_n = 0;
static int idx_seen_before(dev_t d, ino_t i) {
	int k;
	for (k = 0; k < idx_seen_n; k++) if (idx_seen_dev[k] == d && idx_seen_ino[k] == i) return 1;
	if (idx_seen_n < IDX_SEEN_MAX) { idx_seen_dev[idx_seen_n] = d; idx_seen_ino[idx_seen_n] = i; idx_seen_n++; }
	return 0;
}

static int idx_flags(const char* full, int is_dir) {
	int f = 0;
	if (perm(full, OP_RENAME, is_dir)) f |= 1;
	if (perm(full, OP_DELETE, is_dir)) f |= 2;
	if (is_dir) {
		char child[PATH_MAX + 8];
		snprintf(child, sizeof(child), "%s/_new", full);
		if (perm(child, OP_CREATE, 0)) f |= 4;
		if (perm(child, OP_CREATE, 1)) f |= 8;
	}
	return f;
}

static void idx_walk(const char* abs, int depth) {
	struct dirent** names = NULL;
	int n = scandir(abs, &names, sel_all, NULL), i;
	if (n < 0) return;
	for (i = 0; i < n; i++) {
		char full[PATH_MAX], line[PATH_MAX + 32];
		struct stat sb, lsb;
		const char* nm = names[i]->d_name;
		int is_dir, len;
		if (strchr(nm, '\t') || strchr(nm, '\n')) { free(names[i]); continue; }
		snprintf(full, sizeof(full), "%s/%s", abs, nm);
		if (stat(full, &sb) != 0) { free(names[i]); continue; }
		is_dir = S_ISDIR(sb.st_mode);
		{
			char c[6][256];
			int k = split_path(full, c);
			if (k >= 2 && (!strcmp(c[0], "Emus") || !strcmp(c[0], "Tools")) && strcmp(c[1], "rgb30")) { free(names[i]); continue; }
		}
		{
			// flag 16: el archivo ya aparece en otra ruta (enlace simbolico a algo dentro de la raiz, o enlace duro): la busqueda lo omite
			int dup = 0;
			if (!is_dir && lstat(full, &lsb) == 0) {
				if (S_ISLNK(lsb.st_mode)) {
					char real[PATH_MAX];
					if (realpath(full, real) && !strncmp(real, root, root_len) && real[root_len] == '/') dup = 1;
				}
				else if (lsb.st_nlink > 1 && idx_seen_before(lsb.st_dev, lsb.st_ino)) dup = 1;
			}
			len = snprintf(line, sizeof(line), "%c\t%d\t%s\n", is_dir ? 'D' : 'F', idx_flags(full, is_dir) | (dup ? 16 : 0), full + root_len + 1);
		}
		if (len > 0 && (size_t)len < sizeof(line)) nb_add(line, (size_t)len);
		if (is_dir && depth < 24 && lstat(full, &lsb) == 0 && S_ISDIR(lsb.st_mode)) idx_walk(full, depth + 1);
		free(names[i]);
	}
	free(names);
}

// reconstruye el indice (con idx_mx tomado)
static void idx_rebuild_locked(void) {
	char line[64];
	int len;
	nb_len = 0;
	idx_seen_n = 0;
	len = snprintf(line, sizeof(line), "D\t%d\t\n", idx_flags(root, 1));
	nb_add(line, (size_t)len);
	idx_walk(root, 0);
	free(idx_buf);
	idx_buf = nb_buf; idx_len = nb_len; idx_cap = nb_cap;
	nb_buf = NULL; nb_len = nb_cap = 0;
	idx_dirty = 0;
}

static void idx_mark(void) {
	pthread_mutex_lock(&idx_mx);
	idx_dirty = 1;
	pthread_mutex_unlock(&idx_mx);
}

static void* idx_thread(void* a) {
	(void)a;
	pthread_mutex_lock(&idx_mx);
	if (idx_dirty) idx_rebuild_locked();
	pthread_mutex_unlock(&idx_mx);
	return NULL;
}

// nombres de juegos arcade (archivo.zip <TAB> nombre) para la busqueda al crear colecciones
static void h_map(Req* rq) {
	char path[PATH_MAX + 32];
	struct stat sb;
	char* buf;
	FILE* f;
	snprintf(path, sizeof(path), "%s/.system/res/map.txt", root);
	if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size > 8 * 1024 * 1024) {
		send_head(rq->fd, 200, "OK", "text/plain; charset=utf-8", 0, NULL);
		return;
	}
	buf = (char*)malloc((size_t)sb.st_size + 1);
	f = buf ? fopen(path, "rb") : NULL;
	if (!f) { free(buf); json_error(rq->fd, 500, "Internal Server Error", "Cannot read map.txt"); return; }
	{
		size_t n = fread(buf, 1, (size_t)sb.st_size, f);
		fclose(f);
		send_head(rq->fd, 200, "OK", "text/plain; charset=utf-8", (long long)n, NULL);
		send_all(rq->fd, buf, n);
	}
	free(buf);
}

static void h_idx(Req* rq) {
	char* copy;
	size_t n;
	char fr[8] = "";
	query_get(rq->query, "fresh", fr, sizeof(fr));
	pthread_mutex_lock(&idx_mx);
	if (fr[0] == '1') idx_dirty = 1;
	if (idx_dirty || !idx_buf) idx_rebuild_locked();
	n = idx_len;
	copy = (char*)malloc(n + 1);
	if (copy) memcpy(copy, idx_buf, n);
	pthread_mutex_unlock(&idx_mx);
	if (!copy) { json_error(rq->fd, 500, "Internal Server Error", "Out of memory"); return; }
	send_head(rq->fd, 200, "OK", "text/plain; charset=utf-8", (long long)n, NULL);
	send_all(rq->fd, copy, n);
	free(copy);
}

// guarda una coleccion: POST /api/collection?name=Mario[&overwrite=1] con una ruta por linea (relativa a la raiz, con "/" inicial)
static void h_collection(Req* rq) {
	char name[200], ow[8], dir[PATH_MAX], path[PATH_MAX + 300], tmp[PATH_MAX + 310];
	char* body;
	long long remaining;
	size_t got = 0;
	FILE* f;
	int i;
	query_get(rq->query, "name", name, sizeof(name));
	query_get(rq->query, "overwrite", ow, sizeof(ow));
	{
		size_t l = strlen(name);
		while (l > 0 && (name[l - 1] == ' ' || name[l - 1] == '.')) name[--l] = 0;
		while (name[0] == ' ') memmove(name, name + 1, strlen(name));
	}
	if (!name[0] || strlen(name) > 120) { json_error(rq->fd, 400, "Bad Request", "Give the collection a name"); return; }
	for (i = 0; name[i]; i++) if (strchr("/\\:*?\"<>|", name[i]) || (unsigned char)name[i] < 0x20) { json_error(rq->fd, 400, "Bad Request", "The name has characters that are not allowed"); return; }
	if (name[0] == '.') { json_error(rq->fd, 400, "Bad Request", "Invalid name"); return; }
	if (rq->content_length < 0 || rq->content_length > 4 * 1024 * 1024) { json_error(rq->fd, 400, "Bad Request", "Invalid list"); return; }
	body = (char*)malloc((size_t)rq->content_length + 1);
	if (!body) { json_error(rq->fd, 500, "Internal Server Error", "Out of memory"); return; }
	remaining = rq->content_length;
	if (rq->body_have > 0) {
		size_t n = rq->body_have;
		if ((long long)n > remaining) n = (size_t)remaining;
		memcpy(body, rq->body_start, n);
		got = n;
	}
	while ((long long)got < remaining) {
		ssize_t r = recv(rq->fd, body + got, (size_t)(remaining - (long long)got), 0);
		if (r <= 0) { if (r < 0 && errno == EINTR) continue; free(body); json_error(rq->fd, 400, "Bad Request", "Upload interrupted"); return; }
		got += (size_t)r;
	}
	body[got] = 0;
	snprintf(dir, sizeof(dir), "%s/Collections", root);
	if (mkdir(dir, 0755) == 0) {
		// carpeta nueva: se copia map.txt (nombres de juegos arcade) para que MinUI los muestre en las colecciones
		char src[PATH_MAX + 32], dst[PATH_MAX + 32];
		FILE* in;
		snprintf(src, sizeof(src), "%s/.system/res/map.txt", root);
		snprintf(dst, sizeof(dst), "%s/map.txt", dir);
		in = fopen(src, "rb");
		if (in) {
			FILE* out = fopen(dst, "wb");
			if (out) {
				char cb[8192];
				size_t cn;
				while ((cn = fread(cb, 1, sizeof(cb), in)) > 0) fwrite(cb, 1, cn, out);
				fclose(out);
			}
			fclose(in);
		}
	}
	snprintf(path, sizeof(path), "%s/%s.txt", dir, name);
	if (!strcmp(ow, "1") == 0 && access(path, F_OK) == 0) { free(body); json_error(rq->fd, 409, "Conflict", "exists"); return; }
	snprintf(tmp, sizeof(tmp), "%s.part", path);
	f = fopen(tmp, "w");
	if (!f) { free(body); json_error(rq->fd, 500, "Internal Server Error", "Cannot create the collection file"); return; }
	{
		// solo rutas validas dentro de Roms, una por linea
		char* save = NULL;
		char* ln = strtok_r(body, "\n", &save);
		while (ln) {
			size_t l = strlen(ln);
			while (l > 0 && (ln[l - 1] == '\r' || ln[l - 1] == ' ')) ln[--l] = 0;
			if (!strncmp(ln, "/Roms/", 6) && !strstr(ln, "..")) fprintf(f, "%s\n", ln);
			ln = strtok_r(NULL, "\n", &save);
		}
	}
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	free(body);
	if (rename(tmp, path) != 0) { unlink(tmp); json_error(rq->fd, 500, "Internal Server Error", "Cannot save the collection"); return; }
	idx_mark();
	json_ok(rq->fd);
}

// ---------- manejadores ----------

static void h_index(Req* rq, const char* html, size_t len) {
	(void)rq;
	send_head(rq->fd, 200, "OK", "text/html; charset=utf-8", (long long)len, NULL);
	send_all(rq->fd, html, len);
}

static int cmp_dummy(const struct dirent** a, const struct dirent** b) {
	return strcasecmp((*a)->d_name, (*b)->d_name);
}
static int sel_all(const struct dirent* d) {
	size_t l;
	if (d->d_name[0] == '.') return 0;
	if (!strcasecmp(d->d_name, "map.txt")) return 0; // lista de nombres arcade: no se muestra
	l = strlen(d->d_name);
	if (l > 5 && !strcmp(d->d_name + l - 5, ".part")) return 0;
	return 1;
}

static void h_sig(Req* rq) {
	char rel[PATH_MAX], abs[PATH_MAX], msg[96];
	struct stat sb;
	int len;
	query_get(rq->query, "path", rel, sizeof(rel));
	if (resolve(rel, abs, 0) != 0 || stat(abs, &sb) != 0 || !S_ISDIR(sb.st_mode)) { json_error(rq->fd, 404, "Not Found", "Folder not found"); return; }
	len = snprintf(msg, sizeof(msg), "{\"sig\":\"%lld.%ld.%lld\"}", (long long)sb.st_mtim.tv_sec, (long)sb.st_mtim.tv_nsec, (long long)sb.st_ctim.tv_sec);
	send_head(rq->fd, 200, "OK", "application/json", len, NULL);
	send_all(rq->fd, msg, (size_t)len);
}

static void h_list(Req* rq) {
	char rel[PATH_MAX], abs[PATH_MAX];
	struct dirent** names = NULL;
	int n, i, first = 1;
	query_get(rq->query, "path", rel, sizeof(rel));
	if (resolve(rel, abs, 0) != 0) { json_error(rq->fd, 404, "Not Found", "Folder not found"); return; }
	{
		char c[6][256];
		if (split_path(abs, c) == 1 && (!strcmp(c[0], "Emus") || !strcmp(c[0], "Tools"))) {
			char sub[PATH_MAX + 8], msg[300];
			int len;
			snprintf(sub, sizeof(sub), "%s/rgb30", abs);
			if (path_is_dir(sub)) {
				send_head(rq->fd, 200, "OK", "application/json", -1, NULL);
				len = snprintf(msg, sizeof(msg), "{\"redirect\":\"%s/rgb30\"}", c[0]);
				send_all(rq->fd, msg, (size_t)len);
				return;
			}
		}
	}
	n = scandir(abs, &names, sel_all, cmp_dummy);
	if (n < 0) { json_error(rq->fd, 403, "Forbidden", "Cannot read folder"); return; }

	send_head(rq->fd, 200, "OK", "application/json", -1, NULL);
	send_all(rq->fd, "{\"items\":[", 10);
	for (i = 0; i < n; i++) {
		char full[PATH_MAX], esc[1100], line[1300];
		struct stat sb;
		int len;
		snprintf(full, sizeof(full), "%s/%s", abs, names[i]->d_name);
		if (stat(full, &sb) != 0) { free(names[i]); continue; }
		json_escape(names[i]->d_name, esc, sizeof(esc));
		len = snprintf(line, sizeof(line), "%s{\"n\":\"%s\",\"d\":%d,\"s\":%lld,\"t\":%lld,\"r\":%d,\"x\":%d}",
			first ? "" : ",", esc, S_ISDIR(sb.st_mode) ? 1 : 0, (long long)sb.st_size, (long long)sb.st_mtime,
			perm(full, OP_RENAME, S_ISDIR(sb.st_mode)), perm(full, OP_DELETE, S_ISDIR(sb.st_mode)));
		send_all(rq->fd, line, (size_t)len);
		first = 0;
		free(names[i]);
	}
	free(names);
	{
		char tail[64], child[PATH_MAX + 8];
		int len;
		snprintf(child, sizeof(child), "%s/_new", abs);
		len = snprintf(tail, sizeof(tail), "],\"up\":%d,\"mk\":%d}", perm(child, OP_CREATE, 0), perm(child, OP_CREATE, 1));
		send_all(rq->fd, tail, (size_t)len);
	}
}

static void h_get(Req* rq) {
	char rel[PATH_MAX], abs[PATH_MAX], extra[PATH_MAX + 120], esc[PATH_MAX];
	struct stat sb;
	int fd;
	char buf[65536];
	const char* base;
	query_get(rq->query, "path", rel, sizeof(rel));
	if (resolve(rel, abs, 0) != 0 || stat(abs, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		json_error(rq->fd, 404, "Not Found", "File not found");
		return;
	}
	fd = open(abs, O_RDONLY);
	if (fd < 0) { json_error(rq->fd, 403, "Forbidden", "Cannot read file"); return; }
	base = strrchr(abs, '/');
	base = base ? base + 1 : abs;
	{
		char enc[PATH_MAX * 3];
		size_t o = 0, i;
		for (i = 0; base[i] && o + 4 < sizeof(enc); i++) {
			unsigned char c = (unsigned char)base[i];
			if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '-' || c == '_') enc[o++] = (char)c;
			else o += (size_t)snprintf(enc + o, sizeof(enc) - o, "%%%02X", c);
		}
		enc[o] = 0;
		(void)esc;
		snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename*=UTF-8''%s\r\n", enc);
	}
	{
		char vw[8] = "";
		const char* ct = "application/octet-stream";
		const char* dot = strrchr(base, '.');
		query_get(rq->query, "view", vw, sizeof(vw));
		if (vw[0] == '1' && dot) {
			if (!strcasecmp(dot, ".png")) ct = "image/png";
			else if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) ct = "image/jpeg";
			else if (!strcasecmp(dot, ".gif")) ct = "image/gif";
			else if (!strcasecmp(dot, ".webp")) ct = "image/webp";
			else if (!strcasecmp(dot, ".bmp")) ct = "image/bmp";
			if (strcmp(ct, "application/octet-stream")) snprintf(extra, sizeof(extra), "Content-Disposition: inline\r\nX-Content-Type-Options: nosniff\r\n");
		}
		send_head(rq->fd, 200, "OK", ct, (long long)sb.st_size, extra);
	}
	for (;;) {
		ssize_t r = read(fd, buf, sizeof(buf));
		if (r <= 0) break;
		if (send_all(rq->fd, buf, (size_t)r) != 0) break;
	}
	close(fd);
}


// ---------- respaldo: carpeta (Saves) como .zip sin compresion, enviado en streaming ----------

typedef struct ZEnt { char name[PATH_MAX]; uint32_t crc, size, off; uint16_t dt, dd; } ZEnt;
typedef struct ZCtx { int fd; ZEnt* e; size_t n, cap; uint64_t pos; int err; uint32_t table[256]; } ZCtx;

static void z_put(ZCtx* z, const void* b, size_t n) {
	if (!z->err && send_all(z->fd, b, n) != 0) z->err = 1;
	z->pos += n;
}
static void z16(unsigned char* p, uint16_t v) { p[0] = v & 255; p[1] = v >> 8; }
static void z32(unsigned char* p, uint32_t v) { z16(p, v & 0xffff); z16(p + 2, (uint16_t)(v >> 16)); }

static void z_file(ZCtx* z, const char* full, const char* name, const struct stat* sb) {
	int fd;
	unsigned char h[30], d[16];
	char buf[32768];
	uint32_t crc = 0xffffffffu, total = 0;
	struct tm tmv;
	time_t mt = sb->st_mtime;
	ZEnt* e;
	size_t nl = strlen(name);
	if (z->err || sb->st_size >= 0xffffff00LL || nl > 1000) return;
	fd = open(full, O_RDONLY);
	if (fd < 0) return;
	if (z->n == z->cap) {
		size_t nc = z->cap ? z->cap * 2 : 256;
		ZEnt* ne = (ZEnt*)realloc(z->e, nc * sizeof(ZEnt));
		if (!ne) { close(fd); z->err = 1; return; }
		z->e = ne; z->cap = nc;
	}
	e = &z->e[z->n++];
	localtime_r(&mt, &tmv);
	if (tmv.tm_year < 80) { tmv.tm_year = 80; tmv.tm_mon = 0; tmv.tm_mday = 1; tmv.tm_hour = tmv.tm_min = tmv.tm_sec = 0; }
	e->dt = (uint16_t)((tmv.tm_hour << 11) | (tmv.tm_min << 5) | (tmv.tm_sec / 2));
	e->dd = (uint16_t)(((tmv.tm_year - 80) << 9) | ((tmv.tm_mon + 1) << 5) | tmv.tm_mday);
	snprintf(e->name, sizeof(e->name), "%s", name);
	e->off = (uint32_t)z->pos;
	memset(h, 0, sizeof(h));
	z32(h, 0x04034b50); z16(h + 4, 20); z16(h + 6, 0x0808); z16(h + 8, 0);
	z16(h + 10, e->dt); z16(h + 12, e->dd); z16(h + 26, (uint16_t)nl);
	z_put(z, h, 30); z_put(z, name, nl);
	for (;;) {
		ssize_t r = read(fd, buf, sizeof(buf));
		ssize_t i;
		if (r <= 0) break;
		for (i = 0; i < r; i++) crc = z->table[(crc ^ (unsigned char)buf[i]) & 255] ^ (crc >> 8);
		total += (uint32_t)r;
		z_put(z, buf, (size_t)r);
		if (z->err) break;
	}
	close(fd);
	crc ^= 0xffffffffu;
	e->crc = crc; e->size = total;
	z32(d, 0x08074b50); z32(d + 4, crc); z32(d + 8, total); z32(d + 12, total);
	z_put(z, d, 16);
}

static void z_walk(ZCtx* z, const char* abs, const char* rel, int depth) {
	DIR* dp = opendir(abs);
	struct dirent* de;
	if (!dp) return;
	while (!z->err && (de = readdir(dp))) {
		char full[PATH_MAX], nm[PATH_MAX];
		struct stat sb, lsb;
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		snprintf(full, sizeof(full), "%s/%s", abs, de->d_name);
		snprintf(nm, sizeof(nm), "%s/%s", rel, de->d_name);
		if (lstat(full, &lsb) != 0 || stat(full, &sb) != 0) continue;
		if (S_ISDIR(sb.st_mode)) { if (!S_ISLNK(lsb.st_mode) && depth < 24) z_walk(z, full, nm, depth + 1); }
		else if (S_ISREG(sb.st_mode)) z_file(z, full, nm, &sb);
	}
	closedir(dp);
}

static void h_zip(Req* rq) {
	char rel[PATH_MAX], abs[PATH_MAX], extra[200];
	struct stat sb;
	ZCtx z;
	size_t i, cdstart;
	unsigned char c[46], end[22];
	time_t now = time(NULL);
	struct tm tmv;
	uint32_t k, j;
	query_get(rq->query, "path", rel, sizeof(rel));
	if (!rel[0] || resolve(rel, abs, 0) != 0 || stat(abs, &sb) != 0 || !S_ISDIR(sb.st_mode)) { json_error(rq->fd, 404, "Not Found", "Folder not found"); return; }
	memset(&z, 0, sizeof(z));
	z.fd = rq->fd;
	for (k = 0; k < 256; k++) { uint32_t v = k; for (j = 0; j < 8; j++) v = (v & 1) ? (v >> 1) ^ 0xedb88320u : v >> 1; z.table[k] = v; }
	localtime_r(&now, &tmv);
	{
		const char* b = strrchr(rel, '/');
		b = b ? b + 1 : rel;
		snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%.60s_%04d-%02d-%02d.zip\"\r\n", b, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
	}
	send_head(rq->fd, 200, "OK", "application/zip", -1, extra);
	z_walk(&z, abs, rel[0] == '/' ? rel + 1 : rel, 0);
	cdstart = (size_t)z.pos;
	for (i = 0; i < z.n && !z.err; i++) {
		ZEnt* e = &z.e[i];
		size_t nl = strlen(e->name);
		memset(c, 0, sizeof(c));
		z32(c, 0x02014b50); z16(c + 4, 20); z16(c + 6, 20); z16(c + 8, 0x0808); z16(c + 10, 0);
		z16(c + 12, e->dt); z16(c + 14, e->dd); z32(c + 16, e->crc); z32(c + 20, e->size); z32(c + 24, e->size);
		z16(c + 28, (uint16_t)nl); z32(c + 42, e->off);
		z_put(&z, c, 46); z_put(&z, e->name, nl);
	}
	memset(end, 0, sizeof(end));
	z32(end, 0x06054b50); z16(end + 8, (uint16_t)(z.n > 65535 ? 65535 : z.n)); z16(end + 10, (uint16_t)(z.n > 65535 ? 65535 : z.n));
	z32(end + 12, (uint32_t)(z.pos - cdstart)); z32(end + 16, (uint32_t)cdstart);
	z_put(&z, end, 22);
	free(z.e);
}


// ---------- restaurar: importa un .zip (sin comprimir o deflate) dentro de Saves ----------

typedef struct Inf { const unsigned char* in; size_t inlen, incnt; long bitbuf; int bitcnt; unsigned char* out; size_t outlen, outcnt; int err; } Inf;
typedef struct Huff { short count[16]; short symbol[288]; } Huff;

static int inf_bits(Inf* s, int need) {
	long val = s->bitbuf;
	while (s->bitcnt < need) {
		if (s->incnt == s->inlen) { s->err = 1; return 0; }
		val |= (long)s->in[s->incnt++] << s->bitcnt;
		s->bitcnt += 8;
	}
	s->bitbuf = val >> need;
	s->bitcnt -= need;
	return (int)(val & ((1L << need) - 1));
}
static int inf_decode(Inf* s, const Huff* h) {
	int len, code = 0, first = 0, count, index = 0;
	for (len = 1; len <= 15; len++) {
		code |= inf_bits(s, 1);
		if (s->err) return -1;
		count = h->count[len];
		if (code - count < first) return h->symbol[index + (code - first)];
		index += count; first += count; first <<= 1; code <<= 1;
	}
	return -10;
}
static int inf_construct(Huff* h, const short* length, int n) {
	int symbol, len, left;
	short offs[16];
	for (len = 0; len <= 15; len++) h->count[len] = 0;
	for (symbol = 0; symbol < n; symbol++) h->count[length[symbol]]++;
	if (h->count[0] == n) return 0;
	left = 1;
	for (len = 1; len <= 15; len++) { left <<= 1; left -= h->count[len]; if (left < 0) return left; }
	offs[1] = 0;
	for (len = 1; len < 15; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
	for (symbol = 0; symbol < n; symbol++) if (length[symbol] != 0) h->symbol[offs[length[symbol]]++] = (short)symbol;
	return left;
}
static int inf_codes(Inf* s, const Huff* lc, const Huff* dc) {
	static const short lens[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
	static const short lext[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
	static const short dists[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
	static const short dext[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
	int symbol, len;
	size_t dist;
	do {
		symbol = inf_decode(s, lc);
		if (symbol < 0) return symbol;
		if (symbol < 256) {
			if (s->outcnt == s->outlen) return 1;
			s->out[s->outcnt++] = (unsigned char)symbol;
		}
		else if (symbol > 256) {
			symbol -= 257;
			if (symbol >= 29) return -10;
			len = lens[symbol] + inf_bits(s, lext[symbol]);
			symbol = inf_decode(s, dc);
			if (symbol < 0) return symbol;
			if (symbol >= 30) return -10;
			dist = (size_t)(dists[symbol] + inf_bits(s, dext[symbol]));
			if (s->err) return -1;
			if (dist > s->outcnt) return -11;
			if (s->outcnt + (size_t)len > s->outlen) return 1;
			while (len--) { s->out[s->outcnt] = s->out[s->outcnt - dist]; s->outcnt++; }
		}
	} while (symbol != 256);
	return 0;
}
static int inf_block_stored(Inf* s) {
	unsigned len, nlen;
	s->bitbuf = 0; s->bitcnt = 0;
	if (s->incnt + 4 > s->inlen) return 2;
	len = s->in[s->incnt] | (s->in[s->incnt + 1] << 8);
	nlen = s->in[s->incnt + 2] | (s->in[s->incnt + 3] << 8);
	s->incnt += 4;
	if (len != (~nlen & 0xffff)) return -2;
	if (s->incnt + len > s->inlen) return 2;
	if (s->outcnt + len > s->outlen) return 1;
	memcpy(s->out + s->outcnt, s->in + s->incnt, len);
	s->incnt += len; s->outcnt += len;
	return 0;
}
static int inf_block_dyn(Inf* s) {
	static const short order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
	short lengths[320];
	Huff lc, dc;
	int nlen = inf_bits(s, 5) + 257, ndist = inf_bits(s, 5) + 1, ncode = inf_bits(s, 4) + 4, index, err;
	if (nlen > 286 || ndist > 30) return -3;
	for (index = 0; index < ncode; index++) lengths[order[index]] = (short)inf_bits(s, 3);
	for (; index < 19; index++) lengths[order[index]] = 0;
	if (inf_construct(&lc, lengths, 19) != 0) return -4;
	index = 0;
	while (index < nlen + ndist) {
		int symbol = inf_decode(s, &lc);
		if (symbol < 0) return symbol;
		if (symbol < 16) lengths[index++] = (short)symbol;
		else {
			int len = 0;
			if (symbol == 16) { if (index == 0) return -5; len = lengths[index - 1]; symbol = 3 + inf_bits(s, 2); }
			else if (symbol == 17) symbol = 3 + inf_bits(s, 3);
			else symbol = 11 + inf_bits(s, 7);
			if (index + symbol > nlen + ndist) return -6;
			while (symbol--) lengths[index++] = (short)len;
		}
	}
	if (s->err) return -1;
	if (lengths[256] == 0) return -9;
	err = inf_construct(&lc, lengths, nlen);
	if (err && (err < 0 || nlen != lc.count[0] + lc.count[1])) return -7;
	err = inf_construct(&dc, lengths + nlen, ndist);
	if (err && (err < 0 || ndist != dc.count[0] + dc.count[1])) return -8;
	return inf_codes(s, &lc, &dc);
}
static int inf_block_fixed(Inf* s) {
	short lengths[320];
	Huff lc, dc;
	int symbol;
	for (symbol = 0; symbol < 144; symbol++) lengths[symbol] = 8;
	for (; symbol < 256; symbol++) lengths[symbol] = 9;
	for (; symbol < 280; symbol++) lengths[symbol] = 7;
	for (; symbol < 288; symbol++) lengths[symbol] = 8;
	inf_construct(&lc, lengths, 288);
	for (symbol = 0; symbol < 30; symbol++) lengths[symbol] = 5;
	inf_construct(&dc, lengths, 30);
	return inf_codes(s, &lc, &dc);
}
// devuelve 0 si se descomprimio exactamente outlen bytes
static int inflate_raw(const unsigned char* in, size_t inlen, unsigned char* out, size_t outlen) {
	Inf s;
	int last, type, err = 0;
	memset(&s, 0, sizeof(s));
	s.in = in; s.inlen = inlen; s.out = out; s.outlen = outlen;
	do {
		last = inf_bits(&s, 1);
		type = inf_bits(&s, 2);
		if (s.err) return -1;
		err = type == 0 ? inf_block_stored(&s) : type == 1 ? inf_block_fixed(&s) : type == 2 ? inf_block_dyn(&s) : -1;
		if (err) return err;
	} while (!last);
	return s.outcnt == outlen ? 0 : -1;
}

static uint32_t crc_tab[256];
static void crc_init(void) {
	uint32_t k, j;
	if (crc_tab[1]) return;
	for (k = 0; k < 256; k++) { uint32_t v = k; for (j = 0; j < 8; j++) v = (v & 1) ? (v >> 1) ^ 0xedb88320u : v >> 1; crc_tab[k] = v; }
}
static uint32_t crc_calc(const unsigned char* b, size_t n) {
	uint32_t c = 0xffffffffu;
	size_t i;
	for (i = 0; i < n; i++) c = crc_tab[(c ^ b[i]) & 255] ^ (c >> 8);
	return c ^ 0xffffffffu;
}
static unsigned rd16(const unsigned char* p) { return p[0] | (p[1] << 8); }
static uint32_t rd32(const unsigned char* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void mkdirs(char* path) {
	char* p;
	for (p = path + root_len + 1; *p; p++) {
		if (*p == '/') { *p = 0; mkdir(path, 0755); *p = '/'; }
	}
}

// extrae un archivo; 0 = bien
static int imp_entry(int fd, off_t fsize, const unsigned char* c) {
	unsigned flags = rd16(c + 8), method = rd16(c + 10), nl = rd16(c + 28);
	uint32_t crc = rd32(c + 16), csz = rd32(c + 20), usz = rd32(c + 24), lho = rd32(c + 42);
	char name[1024], tgt[PATH_MAX + 16], part[PATH_MAX + 24];
	unsigned char lh[30];
	unsigned char *cb = NULL, *ub = NULL;
	const unsigned char* data;
	size_t i, o = 0;
	int wf, ok = -1;
	const char* nm = (const char*)(c + 46);
	if ((flags & 1) || csz == 0xffffffffu || usz == 0xffffffffu || lho == 0xffffffffu) return -1;
	if (usz > 160u * 1024 * 1024 || csz > 160u * 1024 * 1024 || nl == 0 || nl >= 900) return -1;
	for (i = 0; i < nl; i++) name[o++] = nm[i] == '\\' ? '/' : nm[i];
	name[o] = 0;
	while (name[0] == '/') memmove(name, name + 1, strlen(name));
	if (!name[0] || name[strlen(name) - 1] == '/') return 1; // carpeta: se omite
	if (!strncmp(name, "__MACOSX/", 9)) return 1;
	{
		// ningun componente puede ser ".." ni empezar con "._"
		const char* p = name;
		while (*p) {
			const char* e = strchr(p, '/');
			size_t l = e ? (size_t)(e - p) : strlen(p);
			if ((l == 2 && p[0] == '.' && p[1] == '.') || (l == 0) || (l > 2 && p[0] == '.' && p[1] == '_')) return -1;
			p += l; if (*p == '/') p++;
		}
	}
	if (strncmp(name, "Saves/", 6)) { char t[1024]; snprintf(t, sizeof(t), "Saves/%s", name); snprintf(name, sizeof(name), "%s", t); }
	snprintf(tgt, sizeof(tgt), "%s/%s", root, name);
	if (strlen(tgt) > PATH_MAX - 8) return -1;
	if (pread(fd, lh, 30, lho) != 30 || rd32(lh) != 0x04034b50) return -1;
	{
		off_t doff = (off_t)lho + 30 + rd16(lh + 26) + rd16(lh + 28);
		if (doff + (off_t)csz > fsize) return -1;
		cb = (unsigned char*)malloc(csz ? csz : 1);
		if (!cb) return -1;
		if (csz && pread(fd, cb, csz, doff) != (ssize_t)csz) { free(cb); return -1; }
	}
	if (method == 0) { if (csz != usz) { free(cb); return -1; } data = cb; }
	else if (method == 8) {
		ub = (unsigned char*)malloc(usz ? usz : 1);
		if (!ub) { free(cb); return -1; }
		if (inflate_raw(cb, csz, ub, usz) != 0) { free(cb); free(ub); return -1; }
		data = ub;
	}
	else { free(cb); return -1; }
	if (crc_calc(data, usz) != crc) { free(cb); free(ub); return -1; }
	mkdirs(tgt);
	snprintf(part, sizeof(part), "%s.part", tgt);
	wf = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (wf >= 0) {
		size_t done = 0;
		ok = 0;
		while (done < usz) {
			ssize_t w = write(wf, data + done, usz - done);
			if (w <= 0) { ok = -1; break; }
			done += (size_t)w;
		}
		if (ok == 0 && fsync(wf) != 0) ok = -1;
		close(wf);
		if (ok == 0 && rename(part, tgt) != 0) ok = -1;
		if (ok != 0) unlink(part);
	}
	free(cb); free(ub);
	return ok;
}

static void h_import(Req* rq) {
	char zp[PATH_MAX + 32], msg[160];
	char* buf;
	long long remaining;
	int fd, ok = 1, files = 0, failed = 0;
	off_t fsize;
	unsigned char tail[65557 + 22];
	size_t tl, i, n, cdsz, cdoff;
	unsigned char* cd;
	if (rq->content_length < 22) { json_error(rq->fd, 400, "Bad Request", "That is not a valid ZIP file"); return; }
	crc_init();
	snprintf(zp, sizeof(zp), "%s/.import.zip.part", root);
	fd = open(zp, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) { json_error(rq->fd, 500, "Internal Server Error", "Cannot create the temporary file"); return; }
	buf = (char*)malloc(262144);
	if (!buf) { close(fd); unlink(zp); json_error(rq->fd, 500, "Internal Server Error", "Out of memory"); return; }
	remaining = rq->content_length;
	if (rq->body_have > 0) {
		size_t k = rq->body_have;
		if ((long long)k > remaining) k = (size_t)remaining;
		if (write(fd, rq->body_start, k) != (ssize_t)k) ok = 0;
		remaining -= (long long)k;
	}
	while (ok && remaining > 0) {
		size_t want = remaining > 262144 ? 262144 : (size_t)remaining;
		ssize_t r = recv(rq->fd, buf, want, 0);
		if (r <= 0) { if (r < 0 && errno == EINTR) continue; ok = 0; break; }
		if (write(fd, buf, (size_t)r) != r) { ok = 0; break; }
		remaining -= r;
	}
	free(buf);
	if (!ok) { close(fd); unlink(zp); json_error(rq->fd, 500, "Internal Server Error", "Upload interrupted or disk full"); return; }
	fsize = lseek(fd, 0, SEEK_END);
	tl = fsize > (off_t)sizeof(tail) ? sizeof(tail) : (size_t)fsize;
	if (pread(fd, tail, tl, fsize - (off_t)tl) != (ssize_t)tl) { close(fd); unlink(zp); json_error(rq->fd, 400, "Bad Request", "That is not a valid ZIP file"); return; }
	for (i = tl >= 22 ? tl - 22 + 1 : 0; i > 0; i--) if (rd32(tail + i - 1) == 0x06054b50) break;
	if (i == 0) { close(fd); unlink(zp); json_error(rq->fd, 400, "Bad Request", "That is not a valid ZIP file"); return; }
	{
		const unsigned char* e = tail + i - 1;
		n = rd16(e + 10); cdsz = rd32(e + 12); cdoff = rd32(e + 16);
	}
	if (cdsz > 64u * 1024 * 1024 || (off_t)(cdoff + cdsz) > fsize) { close(fd); unlink(zp); json_error(rq->fd, 400, "Bad Request", "Unsupported or damaged ZIP file"); return; }
	cd = (unsigned char*)malloc(cdsz ? cdsz : 1);
	if (!cd || pread(fd, cd, cdsz, (off_t)cdoff) != (ssize_t)cdsz) { free(cd); close(fd); unlink(zp); json_error(rq->fd, 500, "Internal Server Error", "Cannot read the ZIP file"); return; }
	{
		size_t p = 0, k;
		for (k = 0; k < n && p + 46 <= cdsz; k++) {
			size_t el = 46 + rd16(cd + p + 28) + rd16(cd + p + 30) + rd16(cd + p + 32);
			int r;
			if (rd32(cd + p) != 0x02014b50 || p + el > cdsz) break;
			r = imp_entry(fd, fsize, cd + p);
			if (r == 0) files++; else if (r < 0) failed++;
			p += el;
		}
	}
	free(cd);
	close(fd);
	unlink(zp);
	idx_mark();
	snprintf(msg, sizeof(msg), "{\"ok\":true,\"files\":%d,\"failed\":%d}", files, failed);
	send_head(rq->fd, 200, "OK", "application/json", (long long)strlen(msg), NULL);
	send_all(rq->fd, msg, strlen(msg));
}

static int read_full(int fd, char* buf, size_t n) {
	size_t got = 0;
	while (got < n) {
		ssize_t r = recv(fd, buf + got, n - got, 0);
		if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
		got += (size_t)r;
	}
	return 0;
}

static void h_upload(Req* rq) {
	char rel[PATH_MAX], name[512], dirabs[PATH_MAX], tgt[PATH_MAX], part[PATH_MAX + 8], rel_target[PATH_MAX];
	char* buf;
	long long remaining;
	int fd, ok = 1;
	struct stat sb;
	query_get(rq->query, "path", rel, sizeof(rel));
	query_get(rq->query, "name", name, sizeof(name));
	if (!name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) { json_error(rq->fd, 400, "Bad Request", "Invalid file name"); return; }
	if (rq->content_length < 0) { json_error(rq->fd, 411, "Length Required", "Missing length"); return; }
	if (resolve(rel, dirabs, 0) != 0 || stat(dirabs, &sb) != 0 || !S_ISDIR(sb.st_mode)) { json_error(rq->fd, 404, "Not Found", "Folder not found"); return; }
	snprintf(rel_target, sizeof(rel_target), "%s/%s", rel, name);
	if (resolve(rel_target, tgt, 1) != 0) { json_error(rq->fd, 400, "Bad Request", "Invalid path"); return; }
	if (!perm(tgt, OP_CREATE, 0)) { json_error(rq->fd, 403, "Forbidden", "You can't add files here"); return; }
	snprintf(part, sizeof(part), "%s.part", tgt);

	fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) { json_error(rq->fd, 500, "Internal Server Error", "Cannot create file"); return; }
	buf = (char*)malloc(262144);
	if (!buf) { close(fd); unlink(part); json_error(rq->fd, 500, "Internal Server Error", "Out of memory"); return; }

	remaining = rq->content_length;
	if (rq->body_have > 0) {
		size_t n = rq->body_have;
		if ((long long)n > remaining) n = (size_t)remaining;
		if (write(fd, rq->body_start, n) != (ssize_t)n) ok = 0;
		remaining -= (long long)n;
	}
	while (ok && remaining > 0) {
		size_t want = remaining > 262144 ? 262144 : (size_t)remaining;
		ssize_t r = recv(rq->fd, buf, want, 0);
		if (r <= 0) { if (r < 0 && errno == EINTR) continue; ok = 0; break; }
		if (write(fd, buf, (size_t)r) != r) { ok = 0; break; }
		remaining -= r;
	}
	free(buf);
	if (ok && fsync(fd) != 0) ok = 0;
	close(fd);
	if (!ok) {
		unlink(part);
		json_error(rq->fd, 500, "Internal Server Error", remaining > 0 ? "Upload interrupted or disk full" : "Write failed (disk full?)");
		return;
	}
	if (rename(part, tgt) != 0) { unlink(part); json_error(rq->fd, 500, "Internal Server Error", "Cannot save file"); return; }
	idx_mark();
	json_ok(rq->fd);
}

static void h_mkdir(Req* rq) {
	char rel[PATH_MAX], abs[PATH_MAX];
	query_get(rq->query, "path", rel, sizeof(rel));
	if (resolve(rel, abs, 1) != 0) { json_error(rq->fd, 400, "Bad Request", "Invalid path"); return; }
	if (!perm(abs, OP_CREATE, 1)) { json_error(rq->fd, 403, "Forbidden", "You can't create folders here"); return; }
	if (mkdir(abs, 0755) != 0) { json_error(rq->fd, 409, "Conflict", errno == EEXIST ? "Already exists" : "Cannot create folder"); return; }
	idx_mark();
	json_ok(rq->fd);
}


// ---------- clave de la Web API de RetroAchievements (ra.cfg, campo apikey) ----------

static int key_valid(const char* k, size_t* len) {
	size_t i, n = strlen(k);
	if (n < 16 || n > 64) return 0;
	for (i = 0; i < n; i++) if (!((k[i] >= '0' && k[i] <= '9') || (k[i] >= 'a' && k[i] <= 'z') || (k[i] >= 'A' && k[i] <= 'Z'))) return 0;
	*len = n;
	return 1;
}

static void h_rakey_get(Req* rq) {
	char b[160], key[96] = "";
	FILE* f;
	int set = 0;
	if (!ra_cfg[0]) { json_error(rq->fd, 404, "Not Found", "Not available"); return; }
	f = fopen(ra_cfg, "r");
	if (f) {
		char line[256];
		while (fgets(line, sizeof(line), f)) {
			char* nl = strpbrk(line, "\r\n");
			if (nl) *nl = 0;
			if (!strncmp(line, "apikey=", 7)) { snprintf(key, sizeof(key), "%s", line + 7); break; }
		}
		fclose(f);
	}
	set = key[0] != 0;
	{
		size_t n = strlen(key);
		char head[8] = "";
		int len;
		if (n >= 12) snprintf(head, sizeof(head), "%.6s", key);
		len = snprintf(b, sizeof(b), "{\"set\":%d,\"head\":\"%s\",\"tail\":\"%s\"}", set, head, n >= 12 ? key + n - 6 : (n >= 4 ? key + n - 4 : ""));
		send_head(rq->fd, 200, "OK", "application/json", len, NULL);
		send_all(rq->fd, b, (size_t)len);
	}
}

// guarda la clave (o la quita si viene vacia) conservando el resto de ra.cfg
static void h_rakey_set(Req* rq) {
	char key[160], tmp[PATH_MAX + 8], line[512], dir[PATH_MAX];
	char* body[64];
	int nb = 0, i;
	size_t n = 0;
	FILE* f;
	char* slash;
	if (!ra_cfg[0]) { json_error(rq->fd, 404, "Not Found", "Not available"); return; }
	query_get(rq->query, "key", key, sizeof(key));
	while (key[0] == ' ') memmove(key, key + 1, strlen(key));
	{
		size_t l = strlen(key);
		while (l > 0 && (key[l - 1] == ' ' || key[l - 1] == '\r' || key[l - 1] == '\n')) key[--l] = 0;
	}
	if (key[0] && !key_valid(key, &n)) { json_error(rq->fd, 400, "Bad Request", "That doesn't look like a valid key"); return; }

	f = fopen(ra_cfg, "r");
	if (f) {
		while (nb < 60 && fgets(line, sizeof(line), f)) {
			if (!strncmp(line, "apikey=", 7)) continue;
			body[nb++] = strdup(line);
		}
		fclose(f);
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", ra_cfg);
	f = fopen(tmp, "w");
	if (!f) { for (i = 0; i < nb; i++) free(body[i]); json_error(rq->fd, 500, "Internal Server Error", "Cannot save"); return; }
	for (i = 0; i < nb; i++) {
		size_t l = strlen(body[i]);
		fputs(body[i], f);
		if (l && body[i][l - 1] != '\n') fputc('\n', f);
		free(body[i]);
	}
	if (key[0]) fprintf(f, "apikey=%s\n", key);
	fflush(f);
	fchmod(fileno(f), 0600); // solo el usuario de la consola puede leer la clave
	fsync(fileno(f));
	fclose(f);
	if (rename(tmp, ra_cfg) != 0) { unlink(tmp); json_error(rq->fd, 500, "Internal Server Error", "Cannot save"); return; }

	// otra clave puede ser otra cuenta: se descarga el perfil de nuevo
	snprintf(dir, sizeof(dir), "%s", ra_cfg);
	slash = strrchr(dir, '/');
	if (slash) {
		*slash = 0;
		snprintf(line, sizeof(line), "%s/home/profile.txt", dir);
		unlink(line);
	}
	unlink("/tmp/raprofile.status");
	json_ok(rq->fd);
}

static int rm_cb(const char* p, const struct stat* sb, int flag, struct FTW* ftw) {
	(void)sb; (void)flag; (void)ftw;
	return remove(p);
}

static void h_rm(Req* rq) {
	char rel[PATH_MAX], abs[PATH_MAX];
	query_get(rq->query, "path", rel, sizeof(rel));
	if (resolve(rel, abs, 0) != 0) { json_error(rq->fd, 404, "Not Found", "Not found"); return; }
	if (!perm(abs, OP_DELETE, path_is_dir(abs))) { json_error(rq->fd, 403, "Forbidden", "This item is protected"); return; }
	if (nftw(abs, rm_cb, 16, FTW_DEPTH | FTW_PHYS) != 0) { idx_mark(); json_error(rq->fd, 500, "Internal Server Error", "Could not delete"); return; }
	idx_mark();
	json_ok(rq->fd);
}

static void h_mv(Req* rq) {
	char rel[PATH_MAX], to[PATH_MAX], from_abs[PATH_MAX], to_abs[PATH_MAX];
	query_get(rq->query, "path", rel, sizeof(rel));
	query_get(rq->query, "to", to, sizeof(to));
	if (resolve(rel, from_abs, 0) != 0) { json_error(rq->fd, 404, "Not Found", "Not found"); return; }
	if (resolve(to, to_abs, 1) != 0) { json_error(rq->fd, 400, "Bad Request", "Invalid destination"); return; }
	{
		int d = path_is_dir(from_abs);
		if (!perm(from_abs, OP_RENAME, d) || !perm(to_abs, OP_RENAME, d)) { json_error(rq->fd, 403, "Forbidden", "This item is protected"); return; }
	}
	if (access(to_abs, F_OK) == 0) { json_error(rq->fd, 409, "Conflict", "Destination already exists"); return; }
	if (rename(from_abs, to_abs) != 0) { json_error(rq->fd, 500, "Internal Server Error", "Could not rename"); return; }
	idx_mark();
	json_ok(rq->fd);
}

// ---------- conexion ----------

static void* conn_thread(void* arg) {
	Req rq;
	char* hdr = (char*)malloc(MAX_HEADER + 1);
	size_t have = 0;
	char* end = NULL;
	char* line;
	char* sp1;
	char* sp2;
	char* q;
	struct timeval tv = { 60, 0 };
	extern const char index_html[];
	extern const size_t index_html_len;

	memset(&rq, 0, sizeof(rq));
	rq.fd = (int)(long)arg;
	rq.content_length = -1;
	setsockopt(rq.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(rq.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (!hdr) goto done;

	while (have < MAX_HEADER) {
		ssize_t r = recv(rq.fd, hdr + have, MAX_HEADER - have, 0);
		if (r <= 0) goto done;
		have += (size_t)r;
		hdr[have] = 0;
		end = strstr(hdr, "\r\n\r\n");
		if (end) break;
	}
	if (!end) { json_error(rq.fd, 431, "Request Header Fields Too Large", "Header too large"); goto done; }
	*end = 0;
	rq.body_start = end + 4;
	rq.body_have = have - (size_t)(rq.body_start - hdr);

	line = hdr;
	sp1 = strchr(line, ' ');
	if (!sp1) goto done;
	*sp1++ = 0;
	sp2 = strchr(sp1, ' ');
	if (!sp2) goto done;
	*sp2 = 0;
	snprintf(rq.method, sizeof(rq.method), "%s", line);
	q = strchr(sp1, '?');
	if (q) { *q++ = 0; snprintf(rq.query, sizeof(rq.query), "%s", q); }
	snprintf(rq.path, sizeof(rq.path), "%s", sp1);

	{
		char* h = strstr(sp2 + 1, "\r\n");
		while (h) {
			h += 2;
			if (!strncasecmp(h, "Content-Length:", 15)) rq.content_length = atoll(h + 15);
			h = strstr(h, "\r\n");
		}
	}

	if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/")) h_index(&rq, index_html, index_html_len);
	else if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/api/list")) h_list(&rq);
	else if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/api/index")) h_idx(&rq);
	else if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/api/sig")) h_sig(&rq);
	else if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/api/map")) h_map(&rq);
	else if (!strcmp(rq.method, "POST") && !strcmp(rq.path, "/api/collection")) h_collection(&rq);
	else if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/api/get")) h_get(&rq);
	else if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/api/zip")) h_zip(&rq);
	else if (!strcmp(rq.method, "POST") && !strcmp(rq.path, "/api/import")) h_import(&rq);
	else if (!strcmp(rq.method, "POST") && !strcmp(rq.path, "/api/upload")) h_upload(&rq);
	else if (!strcmp(rq.method, "POST") && !strcmp(rq.path, "/api/mkdir")) h_mkdir(&rq);
	else if (!strcmp(rq.method, "POST") && !strcmp(rq.path, "/api/rm")) h_rm(&rq);
	else if (!strcmp(rq.method, "POST") && !strcmp(rq.path, "/api/mv")) h_mv(&rq);
	else if (!strcmp(rq.method, "GET") && !strcmp(rq.path, "/api/rakey")) h_rakey_get(&rq);
	else if (!strcmp(rq.method, "POST") && !strcmp(rq.path, "/api/rakey")) h_rakey_set(&rq);
	else json_error(rq.fd, 404, "Not Found", "Not found");

done:
	free(hdr);
	shutdown(rq.fd, SHUT_RDWR);
	close(rq.fd);
	pthread_mutex_lock(&conn_mx);
	active_conns--;
	pthread_mutex_unlock(&conn_mx);
	return NULL;
}

#define IDLE_LIMIT 600

int main(int argc, char** argv) {
	int port = argc > 1 ? atoi(argv[1]) : 8080;
	const char* r = argc > 2 ? argv[2] : "/storage/roms";
	if (argc > 3) snprintf(ra_cfg, sizeof(ra_cfg), "%s", argv[3]);
	int s, one = 1;
	struct sockaddr_in addr;

	signal(SIGPIPE, SIG_IGN);
	{
		FILE* pf = fopen("/tmp/filesrv.pid", "w");
		if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
	}
	if (!realpath(r, root)) { fprintf(stderr, "filesrv: bad root %s\n", r); return 1; }
	root_len = strlen(root);
	while (root_len > 1 && root[root_len - 1] == '/') root[--root_len] = 0;

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) return 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((unsigned short)port);
	if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) { fprintf(stderr, "filesrv: cannot bind port %d\n", port); return 2; }
	if (listen(s, 16) != 0) return 3;

	{
		pthread_t it;
		pthread_attr_t ia;
		pthread_attr_init(&ia);
		pthread_attr_setdetachstate(&ia, PTHREAD_CREATE_DETACHED);
		pthread_attr_setstacksize(&ia, 1024 * 1024);
		if (pthread_create(&it, &ia, idx_thread, NULL) != 0) idx_dirty = 1;
		pthread_attr_destroy(&ia);
	}
	time_t last_act = time(NULL);
	for (;;) {
		{
			// sin conexiones ni peticiones durante 10 minutos: el servidor se apaga solo
			struct pollfd pfd = { s, POLLIN, 0 };
			int pr = poll(&pfd, 1, 5000);
			int act;
			pthread_mutex_lock(&conn_mx);
			act = active_conns > 0;
			pthread_mutex_unlock(&conn_mx);
			if (act || pr > 0) last_act = time(NULL);
			if (pr <= 0) {
				if (time(NULL) - last_act >= IDLE_LIMIT) { unlink("/tmp/filesrv.pid"); return 0; }
				continue;
			}
		}
		int c = accept(s, NULL, NULL);
		pthread_t t;
		pthread_attr_t at;
		int busy;
		if (c < 0) { if (errno == EINTR) continue; usleep(100000); continue; }
		setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		pthread_mutex_lock(&conn_mx);
		busy = active_conns >= MAX_CONN;
		if (!busy) active_conns++;
		pthread_mutex_unlock(&conn_mx);
		if (busy) { json_error(c, 503, "Service Unavailable", "Busy"); close(c); continue; }
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		pthread_attr_setstacksize(&at, 512 * 1024);
		if (pthread_create(&t, &at, conn_thread, (void*)(long)c) != 0) {
			pthread_mutex_lock(&conn_mx);
			active_conns--;
			pthread_mutex_unlock(&conn_mx);
			close(c);
		}
		pthread_attr_destroy(&at);
	}
}

const char index_html[] =
	"<!doctype html>\n"
	"<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
	"<title>MaxUI File Transfer</title>\n"
	"<link rel=\"icon\" type=\"image/png\" href=\"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAGAAAABgCAIAAABt+uBvAAAHiUlEQVR42u1bTUwVVxQ+d+a+GXgQUdlpIhqDoVGJP5gYN21csNDoxljtQtyUmJBYWcDCpF21scaNXZloF26ltUSTYqw0trhwU43pT6CNFvsIaUsoBXwPfDNzf7o4cDuFx3t35j2dp71fAnmBN2fOOfc7P3fmXAADAwMDAwMDAwMDAwMDAwMDA4MiIISoz1JKKSXnHABs2w5/Df+Vz+cBwLIsHckyhCU3Ko4HDx4IIfBeSg2UI4TQV6DyCNuDJqFVq1atCv+LUqopzfM9/auUBz3Pk1L6vj8zM4M+opSGFViyeC8JlmWhBrlcDvVwHKcgFzT1k1J6nud7XlQHhW+HOtTV14UVKIdB8a9UZqfTafzt+z7SB//OGEOG60NIQaIbM/nXpPo8MTEBACxgyScjxSDG2MzMrJQSQ0z+F5EYlM/nfd/HbKLPIMYYJhxMOrgqyTMo7KmGhlWoZW1tred5AIBaRmUQmu26brz6ofJga2trFZSzRQZNTk5KKZ89e6YWzff9ycm/VBGJyqDYOWjLli35fH45hZOpYuFoCoJAroCoSdqLnqSFEHiv2tpa9C8GfrWE2BJjcrlcmdKCIIjUBz1//lyVC1VJK8WaykhxXVelnvr6eqxrSIpIcjjnjDHNvkmhpqZmobBaFgCsWbMG/YuOThLhOMLQUI11vEaRc66uSqVSUXNQQ0MD3q65uTn5RjGs2bFjxzZs2ICf0+l0Op2OlCMJIeHeN+pWI3yV4zh4u0o5iJYZWbjsdXVpxjmalE6nLcui1OZcoJ0liz1a4routppOysEKEHV76DgOJmy16cHlQVLHrEVlFjJKqWURxv7dr6I2lNqWZTPGsJroNFO2bdu2TQhhjHHO9XsoQgheyzmXcqGmWZaFromaByvpoAXbbLuIFCmkkKKkhcvDEA2N1K8SQkCCBBmjQX0hIbZgGyEAELaF4I8EIYUEqSNkecaJGmXoZSklAYL+jSSh8g5ChYo8cCGE2GBjWikuoSCDMJXgF1ayc4kOajO4/AuxPUUqw0NKgSzIkgAgAVOJqkcl9CNAbRomkRAinFl1uKC8rLY4ldkwxL6yoaGht7f38OFDQRCIRWKr5SdA8p538+bNCxcu4PKGlUaD0+m67u7ut4+9zRmTUiyWIwIghZDYUt++ffvjc+cCxgpKcF23q6uro6NDSsG5UJdLJCAQzvm333zz4Ucfzs3Nv+wmqKenR2qgq6trSa+omNLZ2akj4ezZs0t6GSXh+PHjOhLOnz//snOQZVm7du/GfRB2Q8szCBbaPXv2qNq/5Hnbrl27ikvA+t3W1oYSlueXHTt2AEA+n3ccZ6UYtG17586dCSRpKQRSo2CGRvOUawpqLxY3IjoSCj+B1NOhnJRU7mZVszoU3DeQCuXQkjqUU+zjO0h/r1Rcgob2cmUJL/7JMlQ/ZJI3T9JBuswn/1cHGQYl3swaBhkHGQZVO4yDjIOMg0wVMw4yVcwwyDDIJGkTYlXoIGJCrCgBiAmxijDjNQ8xCa80XryDCDEOKkqglecOXudn0jhnCxovf3BuUL3DU6CUrl69WudeQaLnCuIzaGZ2tmhgLRBk+/btjWvXwuJRFzWD0djYuG/fPtCYYJydnYWI40JVwaCno6M65rW0tLz/wQcA4HkeGomvknt6epqamjjnxWdghRCZzG+Q3KRqfAaNjY2h3iWzzJkzZz69cmX9+vU40dDyRsvVq1e7u7t1/BsEQSYzBpV4kRsP8YcXhkeGp6amGhsbhRArLS/6iBDybmfniY6Ox48fE0Kam5vVMEZJsycm/nzw3XdQ3vv1ZBiU+S1z//59KDp9oXzEOXddd9u2bVu3bnUcp2SCV0n9xx9/evLrryXvUo0Omp+f/6K/HwBSqVTx5cUxH3QTzuVSSnVCJgiCGzdu6NyiSvugO3e+Gh4ZwXFEjYaRqEloTfkjIyN9fX1Q3oBPkg764/c/Prl4sXiqjlciCSGc88uXL2ezWUppUvEF5c8HXbt27c7gHcuyioz7xuu87969e+nSpWTpU5aDcJ2z2Wxvb+/09LQ6aVER+oyPj59+7zQApGjqVXWQwg/f/3DixAnslcv0EefcsqxcLnfq1Klffv4llUoFLOEzX1b5qw0AAwMDR48eRR/hybp4mzvbtufm5k6ePHnr1i1KackTcS+htFkViQhCyPXr19vb26f+nnJdFw/5RHIN1v6xsbGDBw/29/fbtq0jQfPcZcJnVtWpucHBwbbdbV8ODFBKsfQEQbDSOQk8MIAcwTnevr6+vXv3Dg0NaZYtKeXc/DxmcVYI2HbhNrAqni2pDceRI0cePnwYnnVnjAVB4Pt+EARBEKijl4ihoaEDBw7gtSVPYobR2to6Pj5efMx+Znr68OFD8Yt1hSN28TA9ALS3tx9/55233nxz06ZNBfPxkydPBr/++vPPPrt37x4sHteJ2vKsW7du//79S0i3cOiDEMbYo0ePhoeHq8VB6omPUrempmbz5s1NTU0bN26sr6+XUmaz2UwmMzo6+vTpU6x62GTrp63lDwxKLhv2Ckk9VDIwMDAwMDAwMDAwMDAwMDAweGXwDwd9FbIoRrO5AAAAAElFTkSuQmCC\">\n"
	"<style>\n"
	":root{--bg:#000;--text:#fff;--dim:#999;--pill:#fff;--ptext:#000;--dark:#262626;--line:#2a2a2a;--ok:#30cd60;--bad:#ff5a5a}\n"
	"*{box-sizing:border-box}\n"
	"html{color-scheme:dark}\n"
	"body{margin:0;background:var(--bg);color:var(--text);font:16px/1.4 \"Helvetica Neue\",system-ui,-apple-system,Segoe UI,Roboto,sans-serif}\n"
	"header{padding:18px 20px 8px;max-width:980px;margin:0 auto;display:flex;flex-wrap:wrap;justify-content:space-between;align-items:flex-start;gap:16px}\n"
	"h1{margin:0;font-size:22px;font-weight:700;flex:1 1 300px;min-width:0}\n"
	"h1 span{display:block;color:var(--dim);font-weight:400;font-size:14px;margin-top:2px}\n"
	"main{max-width:980px;margin:0 auto;padding:0 20px 60px}\n"
	".btn,button{background:var(--pill);color:var(--ptext);border:0;border-radius:999px;padding:8px 18px;font:inherit;font-weight:600;cursor:pointer;white-space:nowrap}\n"
	".btn:hover,button:hover{background:#dcdcdc}\n"
	"button:disabled{opacity:.35;cursor:default}\n"
	"button.sm{padding:3px 12px;font-size:13px}\n"
	"button.del:hover{background:var(--bad);color:#fff}\n"
	"button.add{background:var(--ok);color:#000}\n"
	"button.add:hover{filter:brightness(1.1)}\n"
	".top{position:sticky;top:0;z-index:5;background:var(--bg);padding:10px 0 12px;border-bottom:1px solid var(--line)}\n"
	".row1{display:flex;align-items:center;gap:10px;margin-bottom:10px}\n"
	".crumbs{flex:1 1 auto;min-width:0;font-size:15px;color:var(--dim);word-break:break-all}\n"
	".crumbs a{color:#fff;cursor:pointer;text-decoration:none}\n"
	".crumbs a:hover{text-decoration:underline}\n"
	".rowS{display:flex;gap:8px;align-items:center;margin-bottom:8px}\n"
	".row2{display:flex;flex-wrap:wrap;gap:8px;align-items:center}\n"
	".qw{position:relative;flex:1 1 220px;min-width:0;display:flex}\n"
	"#qx{position:absolute;right:6px;top:50%;transform:translateY(-50%);width:26px;height:26px;padding:0;border:0;border-radius:50%;background:#333;color:#fff;font-size:18px;line-height:24px;cursor:pointer}\n"
	"#q::-webkit-search-cancel-button{-webkit-appearance:none;display:none}\n"
	"#q{flex:1 1 auto;width:100%;padding-right:40px!important;min-width:0;background:#111;color:#fff;border:2px solid var(--line);border-radius:999px;padding:7px 16px;font:inherit}\n"
	"#q:focus{outline:0;border-color:#fff}\n"
	".list{margin-top:8px}\n"
	".modal{display:none;position:fixed;inset:0;z-index:20;background:rgba(0,0,0,.92);padding:16px}\n"
	".modal.on{display:flex}\n"
	".mbox{margin:auto;width:100%;max-width:1100px;height:100%;max-height:760px;display:flex;flex-direction:column;background:#000;border:2px solid var(--line);border-radius:24px;padding:16px}\n"
	".mbox h3{margin:0 0 8px;font-size:16px}\n"
	".mcols{flex:1 1 auto;min-height:0;display:flex;gap:16px}\n"
	".mcol{flex:1 1 0;min-width:0;display:flex;flex-direction:column}\n"
	".mcol+.mcol{border-left:1px solid var(--line);padding-left:16px}\n"
	".mcol input{background:#111;color:#fff;border:2px solid var(--line);border-radius:999px;padding:7px 16px;font:inherit;width:100%;margin-bottom:8px}\n"
	".mcol input:focus,.mfoot input:focus{outline:0;border-color:#fff}\n"
	".grip{color:#888;cursor:grab;padding:0 8px 0 2px;user-select:none;touch-action:none;flex:none}\n"
	".row.drg{cursor:grab;user-select:none}\n"
	".row.moving{background:#2a2a2a;outline:1px solid #fff}\n"
	".mlist{flex:1 1 auto;min-height:0;overflow:auto}\n"
	".mfoot{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:12px;padding-top:12px;border-top:1px solid var(--line)}\n"
	".mfoot input{flex:1 1 220px;min-width:0;background:#111;color:#fff;border:2px solid var(--line);border-radius:999px;padding:7px 16px;font:inherit}\n"
	"@media(max-width:700px){.mcols{flex-direction:column}.mcol+.mcol{border-left:0;padding-left:0;border-top:1px solid var(--line);padding-top:8px}}\n"
	".row{display:flex;gap:10px;align-items:center;justify-content:space-between;padding:7px 12px;border-radius:999px}\n"
	".row:hover{background:var(--dark)}\n"
	".name{display:flex;gap:10px;align-items:center;min-width:0;flex:1 1 auto;cursor:pointer}\n"
	".name div{min-width:0}\n"
	".name b{display:block;font-weight:500;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}\n"
	".name small{display:block;color:var(--dim);font-size:12px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}\n"
	".ic{width:20px;text-align:center;flex:none}\n"
	".th{width:44px;height:44px;object-fit:cover;border-radius:8px;background:#222;flex:none;cursor:zoom-in}\n"
	".lb{display:none;position:fixed;inset:0;z-index:30;background:rgba(0,0,0,.95);flex-direction:column;align-items:center;justify-content:center;padding:16px;gap:12px}\n"
	".lb.on{display:flex}\n"
	".lbic{font-size:96px;line-height:1}\n"
	".lb img{max-width:100%;max-height:calc(100% - 60px);object-fit:contain;border-radius:8px}\n"
	".lb .cap{color:#fff;font-weight:600;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}\n"
	".ck{width:18px;height:18px;flex:none;accent-color:#fff;cursor:pointer;margin:0 8px 0 0}\n"
	".row.sel{background:#1e1e1e}\n"
	".act{display:flex;gap:6px;flex:none}\n"
	".empty{padding:28px;text-align:center;color:var(--dim)}\n"
	".note{padding:8px 12px;color:var(--dim);font-size:13px}\n"
	"#dock{position:fixed;left:0;right:0;bottom:0;z-index:6;background:var(--bg);border-top:1px solid var(--line);padding:10px 20px calc(10px + env(safe-area-inset-bottom))}\n"
	"#dock>*{max-width:940px;margin-left:auto;margin-right:auto}\n"
	".drop{border:2px dashed #444;border-radius:999px;padding:8px;text-align:center;color:var(--dim);font-size:14px}\n"
	".drop.on{border-color:#fff;color:#fff}\n"
	".ut{position:fixed;left:50%;transform:translateX(-50%);bottom:calc(var(--dockh,70px) + 14px);width:min(460px,calc(100% - 32px));background:#1c1c1c;border:1px solid #444;border-radius:16px;padding:10px 16px;z-index:9;display:none;box-shadow:0 6px 24px rgba(0,0,0,.6)}\n"
	".ut.on{display:block}\n"
	".utt{display:flex;justify-content:space-between;gap:10px;font-size:14px;font-weight:600}\n"
	".ub{height:6px;border-radius:3px;background:#444;margin-top:8px;overflow:hidden}\n"
	".ub i{display:block;height:100%;width:0;background:#fff;transition:width .15s}\n"
	".ut.done .ub i{background:var(--ok)}.ut.err .ub i{background:var(--bad)}.ut.err .utt span:first-child{color:var(--bad)}\n"
	".toast{position:fixed;left:50%;transform:translateX(-50%);bottom:calc(var(--dockh,70px) + 84px);background:#fff;color:#000;border-radius:999px;padding:8px 20px;font-weight:600;z-index:9;display:none}\n"
	".hbtns{display:flex;gap:8px;margin-left:auto;flex-wrap:wrap}\n"
	".tab.on{background:#555;color:#fff}\n"
	".boxes{flex:1 1 100%;display:flex;justify-content:flex-end}\n"
	".bx{position:absolute;top:8px;right:8px;width:26px;height:26px;padding:0;border-radius:50%;background:#333;color:#fff;font-size:18px;line-height:24px}\n"
	".ra h2{padding-right:32px}\n"
	".ra{position:relative;flex:0 1 400px;background:var(--dark);border-radius:16px;padding:12px 14px}\n"
	".ra h2{margin:0 0 4px;font-size:14px;font-weight:700}\n"
	".ra .d{color:var(--dim);font-size:13px}\n"
	".ra .kr{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px;align-items:center}\n"
	".ra input{flex:1 1 200px;min-width:0;background:#111;color:#fff;border:2px solid var(--line);border-radius:999px;padding:7px 16px;font:inherit}\n"
	".ra input:focus{outline:0;border-color:#fff}\n"
	".ra .saved{font-size:16px;font-weight:600;flex:1 1 auto}\n"
	"#kst{margin-top:6px;font-size:13px}#kst:empty{display:none}#kst.bad{color:var(--bad)}\n"
	"@media(max-width:640px){.act button{padding:3px 9px}.row{border-radius:18px}}\n"
	"</style></head><body>\n"
	"<header><h1>MaxUI File Transfer<span id=\"root\">Manage the games, saves and tools on your console</span></h1>\n"
	"<div class=\"hbtns\"><button id=\"tabS\" class=\"tab\">Saves &amp; Collections</button><button id=\"tabR\" class=\"tab\" style=\"display:none\">RetroAchievements</button></div>\n"
	"<div class=\"boxes\">\n"
	"<div class=\"ra\" id=\"tools\" style=\"display:none\"><button class=\"bx\" data-box=\"tools\" title=\"Close\" aria-label=\"Close\">&times;</button>\n"
	" <h2>Saves and collections</h2>\n"
	" <div class=\"d\">Back up your Saves folder to a .zip, restore it on a clean card, or build a collection of games.</div>\n"
	" <div class=\"kr\"><button id=\"bs\" title=\"Download the Saves folder as a .zip\">Back up Saves</button><label class=\"btn\" id=\"rs\" title=\"Choose a Saves .zip made with Back up Saves and copy its files into the Saves folder\">Restore Saves<input id=\"rsf\" type=\"file\" accept=\".zip,application/zip\" hidden></label><button id=\"cc\">Create Collection</button></div>\n"
	"</div>\n"
	"<div class=\"ra\" id=\"rakey\" style=\"display:none\"><button class=\"bx\" data-box=\"rakey\" title=\"Close\" aria-label=\"Close\">&times;</button>\n"
	" <h2>RetroAchievements</h2>\n"
	" <div class=\"d\">Paste your Web API key to show your profile in RA mode. You can find it on retroachievements.org, in Settings, under Applications. It stays only on this console and is never stored anywhere else.</div>\n"
	" <div class=\"kr\" id=\"kform\"><input id=\"kin\" type=\"password\" placeholder=\"Web API key\" autocomplete=\"off\" spellcheck=\"false\"><button id=\"ksave\">Save</button></div>\n"
	" <div class=\"kr\" id=\"ksaved\" style=\"display:none\"><span class=\"saved\" id=\"ktxt\"></span><button class=\"del\" id=\"kclr\">Remove</button></div>\n"
	" <div id=\"kst\"></div>\n"
	"</div>\n"
	"</div></header>\n"
	"<main>\n"
	"<div class=\"top\">\n"
	" <div class=\"row1\"><button id=\"bk\" title=\"Go up one folder\">&#8593; Up</button><div class=\"crumbs\" id=\"crumbs\"></div></div>\n"
	" <div class=\"rowS\"><span class=\"qw\"><input id=\"q\" type=\"search\" placeholder=\"Search all files and folders\" autocomplete=\"off\" spellcheck=\"false\"><button id=\"qx\" type=\"button\" title=\"Clear\" aria-label=\"Clear search\" style=\"display:none\">&times;</button></span><button id=\"rf\">Refresh</button></div>\n"
	" <div class=\"row2\">\n"
	"  <label class=\"btn\" id=\"upl\">Upload files<input id=\"pick\" type=\"file\" multiple hidden></label>\n"
	"  <label class=\"btn\" id=\"upd\">Upload folder<input id=\"pickd\" type=\"file\" webkitdirectory multiple hidden></label>\n"
	"  <button id=\"mk\">New folder</button>\n"
	"  <button id=\"bEdit\" disabled>Edit</button>\n"
	"  <button id=\"bRen\" disabled>Rename</button>\n"
	"  <button class=\"del\" id=\"bDel\" disabled>Delete</button>\n"
	" </div>\n"
	"</div>\n"
	"<div class=\"list\" id=\"list\"></div>\n"
	"</main>\n"
	"<div id=\"dock\"><div class=\"drop\" id=\"drop\">Drop files or folders anywhere on this page to upload to the current folder</div>\n"
	"</div>\n"
	"<div class=\"ut\" id=\"ut\"><div class=\"utt\" id=\"utt\"></div><div class=\"ub\"><i id=\"utb\"></i></div></div>\n"
	"<div class=\"modal\" id=\"cm\"><div class=\"mbox\">\n"
	" <div class=\"mcols\">\n"
	"  <div class=\"mcol\"><h3>Find games</h3><input id=\"cq\" type=\"search\" placeholder=\"Search games in Roms\" autocomplete=\"off\" spellcheck=\"false\"><div class=\"mlist\" id=\"cres\"></div></div>\n"
	"  <div class=\"mcol\"><h3 id=\"chd\">Games in this collection</h3><div class=\"mlist\" id=\"citems\"></div></div>\n"
	" </div>\n"
	" <div class=\"mfoot\"><input id=\"cname\" placeholder=\"Collection name\" maxlength=\"100\" autocomplete=\"off\" spellcheck=\"false\"><button id=\"cok\">Confirm collection</button><button id=\"ccancel\">Cancel</button></div>\n"
	"</div></div>\n"
	"<div class=\"lb\" id=\"lb\"><img id=\"lbi\" alt=\"\"><div class=\"lbic\" id=\"lbic\">&#128196;</div><div class=\"cap\" id=\"lbc\"></div><div><button id=\"lbd\">Download</button> <button id=\"lbx\">Close</button></div></div>\n"
	"<div class=\"toast\" id=\"toast\"></div>\n"
	"<script>\n"
	"var cwd=\"\",dirs={},items=[],loaded=false,col={on:false,list:[],edit:\"\"},query=\"\";\n"
	"function $(i){return document.getElementById(i)}\n"
	"function enc(p){return encodeURIComponent(p)}\n"
	"function api(path,params,opt){var q=Object.keys(params||{}).map(function(k){return k+\"=\"+enc(params[k])}).join(\"&\");return fetch(path+(q?\"?\"+q:\"\"),opt||{}).then(function(r){return r.json().then(function(j){if(!r.ok||j.error){var e=new Error(j.error||r.status);e.status=r.status;throw e}return j})})}\n"
	"function join(a,b){return a?a+\"/\"+b:b}\n"
	"function base(p){var i=p.lastIndexOf(\"/\");return i<0?p:p.slice(i+1)}\n"
	"function dirOf(p){var i=p.lastIndexOf(\"/\");return i<0?\"\":p.slice(0,i)}\n"
	"function err(e){alert(\"Error: \"+e.message)}\n"
	"function toast(t){var e=$(\"toast\");e.textContent=t;e.style.display=\"block\";clearTimeout(toast.t);toast.t=setTimeout(function(){e.style.display=\"none\"},3500)}\n"
	"/* ---- indice: se descarga una vez y toda la navegacion sale de memoria ---- */\n"
	"function parseIndex(txt){\n"
	" var nd={},ni=[];\n"
	" txt.split(\"\\n\").forEach(function(ln){\n"
	"  if(!ln)return;var a=ln.split(\"\\t\");if(a.length<3)return;var d=a[0]==\"D\",f=+a[1],p=a[2];\n"
	"  if(p===\"\"){nd[\"\"]={up:!!(f&4),mk:!!(f&8),kids:[]};return}\n"
	"  var e={p:p,n:base(p),d:d,r:!!(f&1),x:!!(f&2),al:!!(f&16),pl:p.toLowerCase(),a:\"\"};\n"
	"  ni.push(e);\n"
	"  if(d)nd[p]={up:!!(f&4),mk:!!(f&8),kids:[]};\n"
	" });\n"
	" ni.forEach(function(e){var par=dirOf(e.p);if(nd[par])nd[par].kids.push(e)});\n"
	" dirs=nd;items=ni;loaded=true;if(amap)applyMap();\n"
	"}\n"
	"function loadIndex(fresh){\n"
	" return fetch(\"/api/index\"+(fresh===true?\"?fresh=1\":\"\")).then(function(r){if(!r.ok)throw new Error(\"Could not read the file list\");return r.text()}).then(function(t){parseIndex(t);if(!dirs[cwd])cwd=nearest(cwd);render()});\n"
	"}\n"
	"function refreshDir(p){\n"
	" return api(\"/api/list\",{path:p}).then(function(j){\n"
	"  if(j.redirect||!j.items)return false;\n"
	"  var d=dirs[p];if(!d)return false;\n"
	"  var old={},keep={};d.kids.forEach(function(e){old[e.n]=e});\n"
	"  var kids=[];\n"
	"  j.items.forEach(function(it){var q=join(p,it.n),o=old[it.n];keep[it.n]=1;\n"
	"   var e={p:q,n:it.n,d:!!it.d,r:!!it.r,x:!!it.x,al:o?o.al:false,pl:q.toLowerCase(),a:\"\"};\n"
	"   kids.push(e);if(e.d&&!dirs[q])dirs[q]={up:false,mk:false,kids:[]}});\n"
	"  var gone=[];d.kids.forEach(function(e){if(!keep[e.n])gone.push(e.p)});\n"
	"  var pre=p?p+\"/\":\"\";\n"
	"  gone.forEach(function(g){Object.keys(dirs).forEach(function(k){if(k==g||k.indexOf(g+\"/\")==0)delete dirs[k]})});\n"
	"  items=items.filter(function(e){if(dirOf(e.p)==p)return false;for(var i=0;i<gone.length;i++){if(e.p==gone[i]||e.p.indexOf(gone[i]+\"/\")==0)return false}return true}).concat(kids);\n"
	"  d.kids=kids;d.up=!!j.up;d.mk=!!j.mk;\n"
	"  if(amap)applyMap();\n"
	"  return true});\n"
	"}\n"
	"var watchSig=null,watchBusy=false;\n"
	"function watchTick(){\n"
	" if(!loaded||watchBusy||document.hidden||query||col.on||$(\"lb\").className.indexOf(\"on\")>=0||$(\"ut\").className.indexOf(\"on\")>=0)return;\n"
	" watchBusy=true;var p=cwd;\n"
	" api(\"/api/sig\",{path:p}).then(function(j){\n"
	"  if(p!==cwd)return;\n"
	"  if(watchSig!==null&&watchSig.p===p&&watchSig.s!==j.sig){return refreshDir(p).then(function(ok){if(ok&&p===cwd)render()})}\n"
	" }).then(function(){return api(\"/api/sig\",{path:p})}).then(function(j){watchSig={p:p,s:j.sig}}).catch(function(){}).then(function(){watchBusy=false});\n"
	"}\n"
	"setInterval(watchTick,2500);\n"
	"document.addEventListener(\"visibilitychange\",function(){if(!document.hidden){watchSig=null;watchTick()}});\n"
	"function nearest(p){while(p&&!dirs[p])p=dirOf(p);return p}\n"
	"/* ---- navegacion ---- */\n"
	"function redirect(p){if((p==\"Emus\"||p==\"Tools\")&&dirs[p+\"/rgb30\"])return p+\"/rgb30\";return p}\n"
	"function parentOf(p){var a=p.split(\"/\").filter(Boolean);if(a.length==2&&a[1]==\"rgb30\"&&(a[0]==\"Emus\"||a[0]==\"Tools\"))return \"\";return a.slice(0,-1).join(\"/\")}\n"
	"function go(p,rep){p=redirect(p);cwd=p;var h=\"#\"+enc(p);if(rep)history.replaceState({p:p},\"\",h);else if(location.hash!==h)history.pushState({p:p},\"\",h);clearSearch(true);watchSig=null;render();window.scrollTo(0,0);api(\"/api/sig\",{path:p}).then(function(j){if(p===cwd)watchSig={p:p,s:j.sig};return refreshDir(p)}).then(function(ok){if(ok&&p===cwd)render()}).catch(function(){})}\n"
	"function hashPath(){try{return decodeURIComponent(location.hash.slice(1))}catch(e){return \"\"}}\n"
	"window.onpopstate=function(){cwd=redirect(hashPath());if(loaded&&!dirs[cwd])cwd=nearest(cwd);clearSearch(true);render()};\n"
	"function inRoms(p){return p==\"Roms\"||p.indexOf(\"Roms/\")==0}\n"
	"/* ---- coleccion ---- */\n"
	"function inCol(p){return col.list.indexOf(\"/\"+p)>=0}\n"
	"function colAdd(p){if(!inCol(p)){col.list.push(\"/\"+p);cmRender()}}\n"
	"function colDel(p){var i=col.list.indexOf(\"/\"+p);if(i>=0){col.list.splice(i,1);cmRender()}}\n"
	"/* nombres de juegos arcade: map.txt (archivo.zip <TAB> nombre) */\n"
	"var amap=null,amapP=null;\n"
	"function isFbn(p){return /\\(FBN\\)/i.test(dirOf(p))}\n"
	"function applyMap(){items.forEach(function(e){if(!e.d&&amap&&isFbn(e.p)){e.a=amap[e.n.toLowerCase()]||\"\"}else e.a=\"\"})}\n"
	"function loadMap(){\n"
	" if(amap)return Promise.resolve();if(amapP)return amapP;\n"
	" amapP=fetch(\"/api/map\").then(function(r){return r.ok?r.text():\"\"}).then(function(t){var m={};t.split(\"\\n\").forEach(function(ln){ln=ln.replace(/\\r$/,\"\");var i=ln.indexOf(\"\\t\");if(i>0)m[ln.slice(0,i).toLowerCase()]=ln.slice(i+1)});amap=m;amapP=null;applyMap()}).catch(function(){amap={};amapP=null});\n"
	" return amapP;\n"
	"}\n"
	"function niceName(p){var n=base(p);if(amap&&isFbn(p)){var a=amap[n.toLowerCase()];if(a)return a}return n}\n"
	"function isPcm(n){return /\\.(pcm|msu)$/i.test(n)||/\\([^)]*\\bdisc\\b[^)]*\\)/i.test(n)}\n"
	"function cmRow(name,sub,tip,actions){var r=document.createElement(\"div\");r.className=\"row\";var nm=document.createElement(\"div\");nm.className=\"name\";var w=document.createElement(\"div\");var b=document.createElement(\"b\");b.textContent=name;b.title=tip;var sm=document.createElement(\"small\");sm.textContent=sub;w.appendChild(b);w.appendChild(sm);nm.appendChild(w);var a=document.createElement(\"div\");a.className=\"act\";actions.forEach(function(x){a.appendChild(x)});r.appendChild(nm);r.appendChild(a);return r}\n"
	"function cmDragInit(){\n"
	" var L=$(\"citems\"),cur=null,pid=null;\n"
	" L.addEventListener(\"pointerdown\",function(ev){\n"
	"  var r=ev.target.closest&&ev.target.closest(\".row.drg\");if(!r||ev.target.closest(\".act\"))return;\n"
	"  if(ev.pointerType===\"touch\"&&!ev.target.closest(\".grip\"))return;\n"
	"  if(ev.pointerType===\"mouse\"&&ev.button!==0)return;\n"
	"  cur=r;pid=ev.pointerId;r.classList.add(\"moving\");try{L.setPointerCapture(pid)}catch(e){}ev.preventDefault()});\n"
	" L.addEventListener(\"pointermove\",function(ev){\n"
	"  if(!cur||ev.pointerId!==pid)return;\n"
	"  var rows=[].slice.call(L.querySelectorAll(\".row.drg\")),y=ev.clientY,lr=L.getBoundingClientRect();\n"
	"  if(y<lr.top+30)L.scrollTop-=12;else if(y>lr.bottom-30)L.scrollTop+=12;\n"
	"  for(var i=0;i<rows.length;i++){var o=rows[i];if(o===cur)continue;var b=o.getBoundingClientRect();\n"
	"   if(y>b.top&&y<b.bottom){if(y<b.top+b.height/2)L.insertBefore(cur,o);else L.insertBefore(cur,o.nextSibling);break}}\n"
	"  ev.preventDefault()});\n"
	" function end(ev){if(!cur||ev.pointerId!==pid)return;cur.classList.remove(\"moving\");try{L.releasePointerCapture(pid)}catch(e){}cur=null;\n"
	"  col.list=[].slice.call(L.querySelectorAll(\".row.drg\")).map(function(r){return r.dataset.p});cmRender()}\n"
	" L.addEventListener(\"pointerup\",end);L.addEventListener(\"pointercancel\",end);\n"
	"}\n"
	"cmDragInit();\n"
	"function cmRender(){\n"
	" var m=$(\"cm\");m.className=\"modal\"+(col.on?\" on\":\"\");if(!col.on)return;\n"
	" var n=col.list.length;$(\"chd\").textContent=\"Games in this collection (\"+n+\")\";$(\"cok\").disabled=!n;$(\"cok\").textContent=col.edit?\"Save changes\":\"Confirm collection\";\n"
	" var L=$(\"citems\");L.textContent=\"\";\n"
	" if(!n){var e=document.createElement(\"div\");e.className=\"empty\";e.textContent=\"Nothing added yet\";L.appendChild(e)}\n"
	" var cnt={};col.list.forEach(function(p){var k=niceName(p);cnt[k]=(cnt[k]||0)+1});\n"
	" col.list.forEach(function(p){var nn=niceName(p),dup=cnt[nn]>1&&nn!==base(p);var rw=cmRow(nn,dirOf(p).replace(/^\\/Roms\\/?/,\"\")+(dup?\" \\u00b7 \"+base(p):\"\"),p,[btn(\"Remove\",\"del\",function(){colDel(p.slice(1))})]);rw.dataset.p=p;rw.classList.add(\"drg\");var gp=document.createElement(\"span\");gp.className=\"grip\";gp.textContent=\"\\u2630\";gp.title=\"Drag to reorder\";rw.firstChild.insertBefore(gp,rw.firstChild.firstChild);L.appendChild(rw)});\n"
	" var toks=$(\"cq\").value.toLowerCase().split(/\\s+/).filter(Boolean),res=[],pre=cwd?cwd+\"/\":\"\";\n"
	" for(var i=0;i<items.length;i++){var e2=items[i];if(e2.d||e2.al||e2.p.indexOf(\"Roms/\")!=0||isPcm(e2.n))continue;\n"
	"  if(!toks.length){if(e2.p.indexOf(pre)!=0)continue}else{var hay=e2.pl+\" \"+e2.a.toLowerCase(),ok=true;for(var k=0;k<toks.length;k++)if(hay.indexOf(toks[k])<0){ok=false;break}if(!ok)continue}\n"
	"  res.push(e2)}\n"
	" res.sort(function(a,b){return (a.a||a.n).toLowerCase().localeCompare((b.a||b.n).toLowerCase())});\n"
	" var R=$(\"cres\");R.textContent=\"\";\n"
	" if(!res.length){var e3=document.createElement(\"div\");e3.className=\"empty\";e3.textContent=toks.length?\"Nothing found\":\"Type a name to search\";R.appendChild(e3)}\n"
	" var rc={};res.forEach(function(e){if(e.a)rc[e.a]=(rc[e.a]||0)+1});\n"
	" res.slice(0,200).forEach(function(e){var dup=e.a&&rc[e.a]>1;R.appendChild(cmRow(e.a||e.n,dirOf(e.p).replace(/^Roms\\/?/,\"\")+(dup?\" \\u00b7 \"+e.n:\"\"),e.p,[inCol(e.p)?btn(\"ADDED\",\"\",function(){colDel(e.p)}):btn(\"ADD\",\"add\",function(){colAdd(e.p)})]))});\n"
	" if(res.length>200){var mm=document.createElement(\"div\");mm.className=\"note\";mm.textContent=\"Showing 200 of \"+res.length+\". Type more to narrow it down.\";R.appendChild(mm)}\n"
	"}\n"
	"function colOpen(list,name){col={on:true,list:list,edit:name};$(\"cname\").value=name||\"\";$(\"cname\").readOnly=!!name;$(\"cq\").value=\"\";cmRender();render();loadMap().then(function(){cmRender()});$(\"cq\").focus()}\n"
	"function colStart(){colOpen([],\"\")}\n"
	"function colEdit(e){\n"
	" var nm=e.n.replace(/\\.txt$/i,\"\");\n"
	" fetch(\"/api/get?path=\"+enc(e.p)).then(function(r){if(!r.ok)throw new Error(\"Could not read the collection\");return r.text()}).then(function(t){\n"
	"  var seen={},list=[];t.split(\"\\n\").forEach(function(s){s=s.replace(/\\r$/,\"\").trim();if(s.indexOf(\"/Roms/\")==0&&!seen[s]){seen[s]=1;list.push(s)}});\n"
	"  colOpen(list,nm)}).catch(err);\n"
	"}\n"
	"function colStop(){col={on:false,list:[],edit:\"\"};$(\"cname\").readOnly=false;cmRender();render()}\n"
	"$(\"cq\").oninput=cmRender;\n"
	"function colSave(over){\n"
	" var name=$(\"cname\").value.trim();\n"
	" if(!name){alert(\"Give the collection a name first.\");$(\"cname\").focus();return}\n"
	" if(!col.list.length){alert(\"Add at least one game.\");return}\n"
	" var edit=!!col.edit;\n"
	" fetch(\"/api/collection?name=\"+enc(name)+((over||edit)?\"&overwrite=1\":\"\"),{method:\"POST\",body:col.list.join(\"\\n\")+\"\\n\"}).then(function(r){return r.json().then(function(j){return {s:r.status,j:j}})}).then(function(x){\n"
	"  if(x.s==409&&x.j.error==\"exists\"){if(confirm(\"A collection named \\\"\"+name+\"\\\" already exists. Replace it?\"))colSave(true);return}\n"
	"  if(x.s!=200)throw new Error(x.j.error||x.s);\n"
	"  var n=col.list.length;colStop();toast(\"Saved Collections/\"+name+\".txt (\"+n+\" game\"+(n==1?\"\":\"s\")+\")\");loadIndex().catch(err)\n"
	" }).catch(err);\n"
	"}\n"
	"/* ---- dibujo ---- */\n"
	"function crumbs(){var c=$(\"crumbs\");c.textContent=\"\";if(query){c.textContent=\"Search results\";return}\n"
	" var a=document.createElement(\"a\");a.textContent=\"Home\";a.onclick=function(){go(\"\")};c.appendChild(a);var acc=\"\";var parts=cwd.split(\"/\").filter(Boolean);\n"
	" parts.forEach(function(p,ix){acc=join(acc,p);if(ix==1&&(parts[0]==\"Emus\"||parts[0]==\"Tools\")&&p==\"rgb30\")return;var s=document.createElement(\"span\");s.textContent=\" / \";c.appendChild(s);var l=document.createElement(\"a\");l.textContent=p;var t=(ix==0&&(p==\"Emus\"||p==\"Tools\"))?p+\"/rgb30\":acc;l.onclick=function(){go(t)};c.appendChild(l)})}\n"
	"function btn(t,cls,fn){var b=document.createElement(\"button\");b.textContent=t;b.className=\"sm\"+(cls?\" \"+cls:\"\");b.onclick=function(e){e.stopPropagation();fn()};return b}\n"
	"function isImg(n){return /\\.(png|jpe?g|gif|webp|bmp)$/i.test(n)}\n"
	"function openFile(e){$(\"lbi\").style.display=\"none\";$(\"lbic\").style.display=\"\";$(\"lbc\").textContent=e.p;$(\"lb\").className=\"lb on\";$(\"lbd\").onclick=function(){location.href=\"/api/get?path=\"+enc(e.p)}}\n"
	"function openImg(e){$(\"lbi\").style.display=\"\";$(\"lbic\").style.display=\"none\";$(\"lbi\").src=\"/api/get?path=\"+enc(e.p)+\"&view=1\";$(\"lbc\").textContent=e.p;$(\"lb\").className=\"lb on\";$(\"lbd\").onclick=function(){location.href=\"/api/get?path=\"+enc(e.p)}}\n"
	"function closeImg(){$(\"lb\").className=\"lb\";$(\"lbi\").removeAttribute(\"src\")}\n"
	"function rowFor(e,showPath){\n"
	" var r=document.createElement(\"div\");r.className=\"row\";var n=document.createElement(\"div\");n.className=\"name\";\n"
	" var img=!e.d&&isImg(e.n);var ic;\n"
	" if(img){ic=document.createElement(\"img\");ic.className=\"th\";ic.loading=\"lazy\";ic.decoding=\"async\";ic.alt=\"\";ic.src=\"/api/get?path=\"+enc(e.p)+\"&view=1\";ic.onerror=function(){ic.style.visibility=\"hidden\"}}\n"
	" else{ic=document.createElement(\"span\");ic.className=\"ic\";ic.textContent=e.d?\"📁\":\"📄\"}\n"
	" var w=document.createElement(\"div\");var b=document.createElement(\"b\");b.textContent=e.n;b.title=e.n;w.appendChild(b);\n"
	" if(showPath){var s=document.createElement(\"small\");s.textContent=dirOf(e.p)||\"Home\";w.appendChild(s)}\n"
	" var ck=document.createElement(\"input\");ck.type=\"checkbox\";ck.className=\"ck\";ck.title=\"Select\";ck.checked=!!sel[e.p];if(ck.checked)r.classList.add(\"sel\");\n"
	" ck.onclick=function(ev){ev.stopPropagation()};ck.onchange=function(){if(ck.checked){sel[e.p]=e;r.classList.add(\"sel\")}else{delete sel[e.p];r.classList.remove(\"sel\")}selUpdate()};\n"
	" n.appendChild(ck);n.appendChild(ic);n.appendChild(w);\n"
	" n.onclick=function(){if(e.d)go(e.p);else if(img)openImg(e);else openFile(e)};\n"
	" var a=document.createElement(\"div\");a.className=\"act\";\n"
	" r.appendChild(n);r.appendChild(a);return r;\n"
	"}\n"
	"function showBox(id){[\"tools\",\"rakey\"].forEach(function(b){var on=b==id;$(b).style.display=on?\"\":\"none\"});$(\"tabS\").classList.toggle(\"on\",id==\"tools\");$(\"tabR\").classList.toggle(\"on\",id==\"rakey\")}\n"
	"function toggleBox(id){showBox($(id).style.display==\"none\"?id:\"\")}\n"
	"$(\"tabS\").onclick=function(){toggleBox(\"tools\")};$(\"tabR\").onclick=function(){toggleBox(\"rakey\")};\n"
	"[].slice.call(document.querySelectorAll(\".bx\")).forEach(function(b){b.onclick=function(){showBox(\"\")}});\n"
	"var sel={};\n"
	"function selList(){return Object.keys(sel).map(function(k){return sel[k]})}\n"
	"function selUpdate(){var l=selList(),n=l.length,one=n==1?l[0]:null;\n"
	" $(\"bEdit\").disabled=!(one&&!one.d&&/^Collections\\/[^\\/]+\\.txt$/i.test(one.p));\n"
	" $(\"bRen\").disabled=!(one&&one.r);\n"
	" $(\"bDel\").disabled=!(n&&l.every(function(x){return x.x}));\n"
	" $(\"bDel\").textContent=n>1?\"Delete (\"+n+\")\":\"Delete\"}\n"
	"function selClear(){sel={};selUpdate();var l=document.querySelectorAll(\"#list .row.sel\");for(var i=0;i<l.length;i++){l[i].classList.remove(\"sel\");var c=l[i].querySelector(\".ck\");if(c)c.checked=false}}\n"
	"$(\"bEdit\").onclick=function(){var l=selList();if(l.length==1)colEdit(l[0])};\n"
	"$(\"bRen\").onclick=function(){var l=selList();if(l.length!=1)return;var e=l[0],nn=prompt(\"New name\",e.n);if(nn&&nn!==e.n)api(\"/api/mv\",{path:e.p,to:join(dirOf(e.p),nn)},{method:\"POST\"}).then(function(){selClear();return loadIndex()}).catch(err)};\n"
	"$(\"bDel\").onclick=function(){var l=selList();if(!l.length)return;\n"
	" if(!confirm(l.length==1?\"Delete \"+l[0].n+(l[0].d?\" and everything inside it\":\"\")+\"?\":\"Delete these \"+l.length+\" items (folders include everything inside them)?\"))return;\n"
	" var chain=Promise.resolve();l.forEach(function(e){chain=chain.then(function(){return api(\"/api/rm\",{path:e.p},{method:\"POST\"})})});\n"
	" chain.then(function(){selClear();return loadIndex()}).catch(function(e){selClear();loadIndex();err(e)})};\n"
	"function render(){\n"
	" crumbs();var L=$(\"list\");L.textContent=\"\";\n"
	" if(!loaded){var e=document.createElement(\"div\");e.className=\"empty\";e.textContent=\"Reading the file list…\";L.appendChild(e);return}\n"
	" var d=dirs[cwd]||{up:false,mk:false,kids:[]};\n"
	" $(\"upl\").style.display=(d.up&&!query)?\"\":\"none\";$(\"upd\").style.display=((d.up||(cwd==\"Roms\"&&d.mk))&&!query)?\"\":\"none\";$(\"mk\").style.display=(d.mk&&!query)?\"\":\"none\";$(\"drop\").style.display=(d.up||(cwd==\"Roms\"&&d.mk))?\"\":\"none\";\n"
	" $(\"bk\").style.display=(cwd&&!query)?\"\":\"none\";\n"
	"  $(\"q\").placeholder=cwd?\"Search in this folder\":\"Search all files and folders\";\n"
	" if(query){\n"
	"  var toks=query.toLowerCase().split(/\\s+/).filter(Boolean),res=[];\n"
	"  for(var i=0;i<items.length;i++){var e=items[i],ok=!e.al&&(!cwd||e.p.indexOf(cwd+\"/\")==0);for(var k=0;ok&&k<toks.length;k++)if(e.pl.indexOf(toks[k])<0){ok=false}if(ok)res.push(e)}\n"
	"  res.sort(function(a,b){return (b.d-a.d)||a.n.toLowerCase().localeCompare(b.n.toLowerCase())});\n"
	"  if(!res.length){var e2=document.createElement(\"div\");e2.className=\"empty\";e2.textContent=\"Nothing found\";L.appendChild(e2);return}\n"
	"  res.slice(0,300).forEach(function(e){L.appendChild(rowFor(e,true))});\n"
	"  if(res.length>300){var m=document.createElement(\"div\");m.className=\"note\";m.textContent=\"Showing the first 300 of \"+res.length+\" results. Type more to narrow it down.\";L.appendChild(m)}\n"
	"  return;\n"
	" }\n"
	" var it=d.kids.slice().sort(function(a,b){return (b.d-a.d)||a.n.toLowerCase().localeCompare(b.n.toLowerCase())});\n"
	" if(!it.length){var e3=document.createElement(\"div\");e3.className=\"empty\";e3.textContent=\"Empty folder\";L.appendChild(e3)}\n"
	" it.forEach(function(e){L.appendChild(rowFor(e,false))});\n"
	"}\n"
	"function clearSearch(quiet){selClear();query=\"\";$(\"q\").value=\"\";$(\"qx\").style.display=\"none\";if(!quiet)render()}\n"
	"$(\"q\").oninput=function(){selClear();query=this.value.trim();$(\"qx\").style.display=this.value?\"\":\"none\";render()};\n"
	"$(\"qx\").onclick=function(){clearSearch();$(\"qx\").style.display=\"none\";$(\"q\").focus()};\n"
	"$(\"rsf\").onchange=function(){var f=this.files[0];this.value=\"\";if(!f)return;\n"
	" if(!confirm(\"Restore Saves from \"+f.name+\"?\\n\\nThe files inside are copied into the Saves folder. Files with the same name are replaced.\"))return;\n"
	" toast(\"Restoring Saves...\");\n"
	" fetch(\"/api/import\",{method:\"POST\",body:f}).then(function(r){return r.json().then(function(j){if(!r.ok||j.error)throw new Error(j.error||\"Restore failed\");return j})}).then(function(j){toast(j.files+\" file\"+(j.files==1?\"\":\"s\")+\" restored\"+(j.failed?\" (\"+j.failed+\" skipped)\":\"\"));loadIndex()}).catch(function(e){alert(e.message)})};\n"
	"$(\"bs\").onclick=function(){var a=document.createElement(\"a\");a.href=\"/api/zip?path=Saves\";a.download=\"\";document.body.appendChild(a);a.click();a.remove();toast(\"Downloading Saves.zip\")};\n"
	"$(\"q\").onkeydown=function(e){if(e.key==\"Escape\")clearSearch()};\n"
	"/* ---- subida ---- */\n"
	"var ub={on:false,pct:[],done:0,fail:0,t:null};\n"
	"function uDraw(){\n"
	" var el=$(\"ut\"),n=ub.pct.length,s=0;ub.pct.forEach(function(p){s+=p});var avg=n?Math.round(s/n):0,fin=ub.done>=n;\n"
	" el.className=\"ut on\"+(fin?(ub.fail?\" err\":\" done\"):\"\");\n"
	" var t=$(\"utt\");t.textContent=\"\";var a=document.createElement(\"span\"),b=document.createElement(\"span\"),pl=n==1?\"\":\"s\";\n"
	" a.textContent=fin?(ub.fail?\"Uploaded \"+(n-ub.fail)+\" of \"+n+\" file\"+pl+\", \"+ub.fail+\" failed\":\"Uploaded \"+n+\" file\"+pl):\"Uploading \"+n+\" file\"+pl+(n>1?\" (\"+ub.done+\"/\"+n+\")\":\"\");\n"
	" b.textContent=avg+\"%\";t.appendChild(a);t.appendChild(b);$(\"utb\").style.width=avg+\"%\";\n"
	"}\n"
	"function uAdd(k){clearTimeout(ub.t);if(!ub.on||ub.done>=ub.pct.length)ub={on:true,pct:[],done:0,fail:0,t:null};var s=ub.pct.length;for(var i=0;i<k;i++)ub.pct.push(0);uDraw();return s}\n"
	"function uSet(i,p){ub.pct[i]=p;uDraw()}\n"
	"function uEnd(i,ok){ub.pct[i]=100;ub.done++;if(!ok)ub.fail++;uDraw();if(ub.done>=ub.pct.length){clearTimeout(ub.t);ub.t=setTimeout(function(){$(\"ut\").className=\"ut\";ub.on=false},ub.fail?6000:3000)}}\n"
	"function upload(files){var list=Array.prototype.slice.call(files).map(function(f){return f.f?f:{f:f,d:\"\"}});if(!list.length)return;var dir=cwd;var idx=0;var b0=uAdd(list.length);\n"
	" var seen={},mk=[];list.forEach(function(it){var parts=it.d.split(\"/\").filter(Boolean),acc=\"\";parts.forEach(function(p){acc=join(acc,p);if(!seen[acc]){seen[acc]=1;mk.push(acc)}})});\n"
	" function mkdirs(k,done){if(k>=mk.length){done();return}api(\"/api/mkdir\",{path:join(dir,mk[k])},{method:\"POST\"}).then(function(){mkdirs(k+1,done)},function(){mkdirs(k+1,done)})}\n"
	" function next(){if(idx>=list.length){loadIndex().catch(err);return}var k=b0+idx,it=list[idx++],f=it.f;\n"
	"  var x=new XMLHttpRequest();x.open(\"POST\",\"/api/upload?path=\"+enc(join(dir,it.d))+\"&name=\"+enc(f.name));\n"
	"  x.upload.onprogress=function(e){if(e.lengthComputable)uSet(k,Math.min(99,Math.round(e.loaded*100/e.total)))};\n"
	"  x.onload=function(){uEnd(k,x.status==200);next()};\n"
	"  x.onerror=function(){uEnd(k,false);next()};\n"
	"  x.send(f)}\n"
	" mkdirs(0,next)}\n"
	"function walkEntry(en,pre,out){return new Promise(function(res){\n"
	" if(en.isFile){en.file(function(f){out.push({f:f,d:pre});res()},function(){res()})}\n"
	" else if(en.isDirectory){var np=join(pre,en.name),rd=en.createReader(),all=[];\n"
	"  (function rd1(){rd.readEntries(function(a){if(!a.length){Promise.all(all.map(function(c){return walkEntry(c,np,out)})).then(res);return}all=all.concat(Array.prototype.slice.call(a));rd1()},function(){res()})})()}\n"
	" else res()})}\n"
	"function dropFiles(dt){var its=dt.items?Array.prototype.slice.call(dt.items):[];var ents=[];\n"
	" if(its.length&&its[0].webkitGetAsEntry){its.forEach(function(i){var e=i.webkitGetAsEntry();if(e)ents.push(e)});var out=[];Promise.all(ents.map(function(e){return walkEntry(e,\"\",out)})).then(function(){if(out.length)upload(out)})}\n"
	" else if(dt.files.length)upload(dt.files)}\n"
	"function fmt(n){if(n<1024)return n+\" B\";var u=[\"KB\",\"MB\",\"GB\",\"TB\"],i=-1;do{n/=1024;i++}while(n>=1024&&i<3);return n.toFixed(n<10?1:0)+\" \"+u[i]}\n"
	"function pad(){var h=$(\"dock\").offsetHeight;document.querySelector(\"main\").style.paddingBottom=(h+24)+\"px\";document.documentElement.style.setProperty(\"--dockh\",h+\"px\")}\n"
	"if(window.ResizeObserver)new ResizeObserver(pad).observe($(\"dock\"));window.addEventListener(\"resize\",pad);pad();\n"
	"$(\"pick\").onchange=function(){upload(this.files);this.value=\"\"};\n"
	"$(\"pickd\").onchange=function(){var a=Array.prototype.slice.call(this.files).map(function(f){return {f:f,d:dirOf(f.webkitRelativePath||f.name)}});this.value=\"\";if(a.length)upload(a)};\n"
	"$(\"mk\").onclick=function(){var n=prompt(\"Folder name\");if(n)api(\"/api/mkdir\",{path:join(cwd,n)},{method:\"POST\"}).then(loadIndex).catch(err)};\n"
	"$(\"rf\").onclick=function(){$(\"rf\").disabled=true;loadIndex(true).then(function(){toast(\"Updated\")}).catch(err).then(function(){$(\"rf\").disabled=false})};\n"
	"$(\"bk\").onclick=function(){go(parentOf(cwd))};\n"
	"$(\"lbx\").onclick=closeImg;$(\"lb\").onclick=function(ev){if(ev.target==this)closeImg()};document.addEventListener(\"keydown\",function(ev){if(ev.key==\"Escape\"&&$(\"lb\").className.indexOf(\"on\")>=0)closeImg()});\n"
	"$(\"cc\").onclick=colStart;$(\"ccancel\").onclick=colStop;$(\"cok\").onclick=function(){colSave(false)};\n"
	"$(\"cname\").onkeydown=function(e){if(e.key==\"Enter\"&&col.list.length)colSave(false)};\n"
	"var dz=$(\"drop\");[\"dragenter\",\"dragover\"].forEach(function(t){document.addEventListener(t,function(e){e.preventDefault();dz.classList.add(\"on\")})});\n"
	"[\"dragleave\",\"drop\"].forEach(function(t){document.addEventListener(t,function(e){e.preventDefault();dz.classList.remove(\"on\")})});\n"
	"document.addEventListener(\"drop\",function(e){var d=dirs[cwd];if(d&&(d.up||(cwd==\"Roms\"&&d.mk))&&!query&&e.dataTransfer)dropFiles(e.dataTransfer)});\n"
	"cwd=hashPath();history.replaceState({p:cwd},\"\",\"#\"+enc(cwd));\n"
	"render();\n"
	"loadIndex().catch(function(e){var L=$(\"list\");L.textContent=\"\";var d=document.createElement(\"div\");d.className=\"empty\";d.textContent=e.message+\". Press Refresh to try again.\";L.appendChild(d)});\n"
	"/* ---- clave de RetroAchievements ---- */\n"
	"function kmsg(t,c){var e=$(\"kst\");e.textContent=t;e.className=c||\"\"}\n"
	"function kload(){api(\"/api/rakey\").then(function(j){$(\"tabR\").style.display=\"\";$(\"kform\").style.display=j.set?\"none\":\"\";$(\"ksaved\").style.display=j.set?\"\":\"none\";if(j.set)$(\"ktxt\").textContent=\"A key is saved (\"+(j.head?j.head+\"...\":\"...\")+j.tail+\")\"}).catch(function(){})}\n"
	"$(\"ksave\").onclick=function(){var v=$(\"kin\").value.trim();if(!v){kmsg(\"Paste your key first.\",\"bad\");return}api(\"/api/rakey\",{key:v},{method:\"POST\"}).then(function(){$(\"kin\").value=\"\";kmsg(\"\");kload()}).catch(function(e){kmsg(e.message,\"bad\")})};\n"
	"$(\"kclr\").onclick=function(){api(\"/api/rakey\",{key:\"\"},{method:\"POST\"}).then(function(){kmsg(\"\");kload()}).catch(function(e){kmsg(e.message,\"bad\")})};\n"
	"kload();\n"
	"</script>\n"
	"<!--GD-BEGIN-->\n"
	"<!-- MaxUI File Transfer: \"Guides\" module (GameFAQs -> Guides/<TAG>/<ROM>.txt). Uses the page's own index (items/loadIndex), api(), toast() and the collection-window styles. -->\n"
	"<style id=\"gd-style\">\n"
	"#gm .mcol select,#gm .mcol input{flex:none}\n"
	"#gm .mcol select{background:#111;color:#fff;border:2px solid var(--line);border-radius:999px;padding:7px 16px;font:inherit;width:100%;margin-bottom:8px}\n"
	"#gm .mcol select:focus{outline:0;border-color:#fff}\n"
	"#gm .gdc{background:var(--dark);border-radius:16px;padding:12px 14px;font-size:14px}\n"
	"#gm .gdc.ok{outline:2px solid var(--ok)}\n"
	"#gm .gdc pre{margin:8px 0 0;max-height:150px;overflow:auto;font:12px/1.35 ui-monospace,Menlo,Consolas,monospace;color:var(--dim);white-space:pre}\n"
	"#gm .gdc ol{margin:6px 0 0;padding-left:20px;color:var(--dim)}\n"
	"#gm .gdc ol b{color:#fff;font-weight:600}\n"
	"#gm .gdbm{display:inline-block;margin:4px 6px 0 0;padding:6px 16px;border:2px dashed #fff;border-radius:999px;color:#fff;text-decoration:none;cursor:grab;font-weight:600}\n"
	"#gm .gdc details{margin-top:10px;color:var(--dim)}\n"
	"#gm .gdc summary{cursor:pointer}\n"
	"#gm .gdc textarea{width:100%;min-height:90px;margin-top:8px;background:#111;color:#fff;border:2px solid var(--line);border-radius:12px;padding:8px;font:12px ui-monospace,Menlo,Consolas,monospace}\n"
	"#gm .gdc textarea:focus{outline:0;border-color:#fff}\n"
	"#gm .gdd{flex:1 1 260px;min-width:0;color:var(--dim);font-size:13px;word-break:break-all}\n"
	"#gm .gdm{min-height:20px;margin-top:8px;font-size:14px}\n"
	"#gm .gdm.err{color:var(--bad)}#gm .gdm.ok{color:var(--ok)}\n"
	"#gm .mcol:last-child{overflow:auto}\n"
	"@media(max-width:700px){#gm .mcols{overflow:auto}#gm .mcol:last-child{overflow:visible}#gm .mlist{flex:none;max-height:38vh}}\n"
	"</style>\n"
	"<div class=\"modal\" id=\"gm\"><div class=\"mbox\">\n"
	" <div class=\"mcols\">\n"
	"  <div class=\"mcol\"><h3>1 &middot; Game</h3>\n"
	"   <select id=\"gdsys\"></select>\n"
	"   <input id=\"gdq\" type=\"search\" placeholder=\"Filter games\" autocomplete=\"off\" spellcheck=\"false\">\n"
	"   <div class=\"mlist\" id=\"gdlist\"></div>\n"
	"  </div>\n"
	"  <div class=\"mcol\"><h3>2 &middot; Guide from GameFAQs</h3>\n"
	"   <div class=\"gdc\" id=\"gdguide\"></div>\n"
	"  </div>\n"
	" </div>\n"
	" <div class=\"gdm\" id=\"gdmsg\"></div>\n"
	" <div class=\"mfoot\"><span class=\"gdd\" id=\"gddest\"></span><button id=\"gdsearch\">Search on GameFAQs</button><button class=\"add\" id=\"gdsave\" disabled>Save guide</button><button id=\"gdclose\">Close</button></div>\n"
	"</div></div>\n"
	"<script id=\"gd-script\">\n"
	"(function () {\n"
	"	var GF = \"https://gamefaqs.gamespot.com\";\n"
	"	var MAX_BYTES = 8 * 1024 * 1024;\n"
	"	var S = { guide: null, systems: [], sys: null, files: [], have: {}, rom: null };\n"
	"\n"
	"	// GameFAQs platform slug -> tags a ROM folder may use\n"
	"	var PLAT = {\n"
	"		snes: [\"SFC\", \"SNES\", \"SUPA\", \"SUPER\"], nes: [\"FC\", \"NES\"], gba: [\"GBA\", \"MGBA\"], gbc: [\"GBC\"], gameboy: [\"GB\"],\n"
	"		genesis: [\"MD\", \"GEN\", \"GENESIS\", \"MEGADRIVE\"], ds: [\"NDS\", \"DS\"], ps: [\"PS\", \"PSX\", \"PS1\"], n64: [\"N64\"],\n"
	"		sms: [\"SMS\"], gamegear: [\"GG\"], tg16: [\"PCE\", \"TG16\"], ngp: [\"NGP\"], ngpc: [\"NGPC\"], wonderswan: [\"WS\"], wsc: [\"WSC\"],\n"
	"		\"sega-cd\": [\"SEGACD\", \"MDCD\"], saturn: [\"SATURN\"], dreamcast: [\"DC\"], psp: [\"PSP\"], \"32x\": [\"32X\"], atari2600: [\"A2600\", \"2600\"],\n"
	"		lynx: [\"LYNX\"], virtualboy: [\"VB\"], neo: [\"NEOGEO\"], arcade: [\"FBN\", \"MAME\", \"ARCADE\", \"CPS1\", \"CPS2\", \"CPS3\"]\n"
	"	};\n"
	"	var SKIP_EXT = /\\.(txt|jpg|jpeg|png|bmp|gif|xml|cfg|ini|sav|srm|state|st\\d|bak|db|log|json|pdf|md|nfo|cheats?|ips|ups|bps)$/i;\n"
	"\n"
	"	function el(t, c, x) { var e = document.createElement(t); if (c) e.className = c; if (x != null) e.textContent = x; return e; }\n"
	"	function tagOf(folder) { var m = folder.match(/\\(([^()]+)\\)\\s*$/); return m ? m[1] : folder; }\n"
	"	function romBase(fn) {   // same rule the reader uses on the console\n"
	"		var s = fn, d = s.lastIndexOf(\".\");\n"
	"		if (d > 0 && /^\\.zip$/i.test(s.slice(d))) s = s.slice(0, d);\n"
	"		d = s.lastIndexOf(\".\");\n"
	"		if (d > 0 && s.length - d <= 5 && s.slice(d).indexOf(\" \") < 0) s = s.slice(0, d);\n"
	"		return s;\n"
	"	}\n"
	"	function clean(s) { return s.replace(/\\([^)]*\\)|\\[[^\\]]*\\]/g, \" \").replace(/\\s+/g, \" \").trim(); }\n"
	"	function norm(s) { return s.toLowerCase().replace(/&/g, \" and \").replace(/[^a-z0-9À-ɏ]+/g, \" \").trim(); }\n"
	"	function kb(n) { return n < 1048576 ? Math.round(n / 1024) + \" KB\" : (n / 1048576).toFixed(1) + \" MB\"; }\n"
	"	function say(t, cls) { var m = $(\"gdmsg\"); m.textContent = t || \"\"; m.className = \"gdm\" + (cls ? \" \" + cls : \"\"); }\n"
	"	function sBtn(t, cls, fn) { var b = el(\"button\", \"sm\" + (cls ? \" \" + cls : \"\"), t); b.onclick = function (e) { e.stopPropagation(); fn(); }; return b; }\n"
	"\n"
	"	/* ---------- the bookmarklet (runs on the GameFAQs guide page) ---------- */\n"
	"	function bookmarklet() {\n"
	"		var code = \"(function(){var B='\" + location.origin + \"';var F=document.getElementById('faqtext');\" +\n"
	"			\"if(!F){alert('MaxUI: open a GameFAQs guide first (the page that shows the guide text).');return}\" +\n"
	"			\"var q=function(s){var e=document.querySelector(s);return e?e.textContent.replace(/\\\\s+/g,' ').trim():''};\" +\n"
	"			\"var c=document.querySelector('link[rel=canonical]'),u=c?c.href:location.href,m=u.match(/gamefaqs\\\\.gamespot\\\\.com\\\\/([^\\\\/]+)\\\\//);\" +\n"
	"			\"var h1=q('h1.page-title'),i=h1.lastIndexOf('\\\\u2013'),h2=q('h2.title'),a=q('h2.title a.contrib1'),p=h2.match(/\\\\(([^)]+)\\\\)/);\" +\n"
	"			\"var P={type:'maxui-guide',game:i>0?h1.slice(0,i).trim():h1,platform:m?m[1]:'',plat:p?p[1]:'',title:h2,author:a,url:u,\" +\n"
	"			\"text:F.textContent.replace(/\\\\r\\\\n?/g,'\\\\n')};\" +\n"
	"			\"var note=function(s){var d=document.createElement('div');d.textContent=s;d.style.cssText='position:fixed;z-index:2147483647;left:50%;top:16px;transform:translateX(-50%);background:#fff;color:#000;font:600 15px system-ui,sans-serif;padding:10px 22px;border-radius:999px;box-shadow:0 2px 14px rgba(0,0,0,.5)';document.body.appendChild(d);setTimeout(function(){d.remove()},6000)};\" +\n"
	"			\"var fb=function(){var t=document.createElement('textarea');t.value=P.text;t.style.cssText='position:fixed;top:0;left:0;opacity:0';\" +\n"
	"			\"document.body.appendChild(t);t.select();var ok=false;try{ok=document.execCommand('copy')}catch(e){}t.remove();\" +\n"
	"			\"alert(ok?'MaxUI did not answer. The guide text was copied: open MaxUI > Guides and paste it.':'MaxUI did not answer and the text could not be copied.')};\" +\n"
	"			\"var sent=false;window.addEventListener('message',function(e){if(e.origin===B&&e.data&&e.data.type==='maxui-ack')sent=true});\" +\n"
	"			\"var viaOpen=function(){var w=window.open(B+'/#guide','maxui_guides');if(!w){fb();return}\" +\n"
	"			\"var n=0,t=setInterval(function(){if(sent){clearInterval(t);note('Guide sent to MaxUI');return}if(++n>40||w.closed){clearInterval(t);fb();return}try{w.postMessage(P,B)}catch(e){}},300)};\" +\n"
	"			\"var o=window.opener;\" +\n"
	"			\"if(o&&!o.closed){var n=0,t=setInterval(function(){if(sent){clearInterval(t);note('Guide sent to MaxUI. Go back to its tab.');return}if(++n>5){clearInterval(t);viaOpen();return}try{o.postMessage(P,B)}catch(e){}},250)}\" +\n"
	"			\"else viaOpen()})();\";\n"
	"		return \"javascript:\" + code;\n"
	"	}\n"
	"\n"
	"	/* ---------- window ---------- */\n"
	"	function open() { $(\"gm\").classList.add(\"on\"); say(\"\"); renderGuide(); loadSystems(); }\n"
	"	function close() { $(\"gm\").classList.remove(\"on\"); }\n"
	"\n"
	"	function renderGuide() {\n"
	"		var c = $(\"gdguide\"); c.textContent = \"\"; c.className = \"gdc\";\n"
	"		var g = S.guide;\n"
	"		if (g) {\n"
	"			c.classList.add(\"ok\");\n"
	"			var t = el(\"div\"); t.appendChild(el(\"b\", \"\", g.game || \"Pasted text\"));\n"
	"			t.appendChild(document.createTextNode((g.title ? \"  —  \" + g.title : \"\") + \"  ·  \" + kb(new Blob([g.text]).size) + \"  ·  \" + g.text.split(\"\\n\").length + \" lines\"));\n"
	"			c.appendChild(t);\n"
	"			c.appendChild(el(\"pre\", \"\", g.text.split(\"\\n\").filter(function (l) { return l.trim(); }).slice(0, 8).map(function (l) { return l.slice(0, 110); }).join(\"\\n\")));\n"
	"			var d = sBtn(\"Discard\", \"del\", function () { S.guide = null; renderGuide(); updateSave(); }); d.style.marginTop = \"10px\"; c.appendChild(d);\n"
	"			return;\n"
	"		}\n"
	"		var ol = el(\"ol\");\n"
	"		ol.innerHTML = \"<li>Pick the game on the left and press <b>Search on GameFAQs</b> (opens a new tab).</li>\" +\n"
	"			\"<li>Open the guide you want, then click the <b>→ MaxUI</b> bookmark on that page.</li>\" +\n"
	"			\"<li>This window fills in by itself. Check the game and press <b>Save guide</b>.</li>\";\n"
	"		c.appendChild(ol);\n"
	"		var p = el(\"div\"); p.style.marginTop = \"10px\"; p.appendChild(document.createTextNode(\"Bookmark (drag it to your bookmarks bar once):\"));\n"
	"		p.appendChild(el(\"br\"));\n"
	"		var a = el(\"a\", \"gdbm\", \"→ MaxUI\"); a.href = bookmarklet(); a.title = \"Drag to the bookmarks bar\";\n"
	"		a.onclick = function (e) { e.preventDefault(); alert(\"Drag this button to your bookmarks bar, then click it while you are on a GameFAQs guide.\"); };\n"
	"		p.appendChild(a); c.appendChild(p);\n"
	"		var det = el(\"details\"); det.appendChild(el(\"summary\", \"\", \"The bookmark does not work: paste the text instead\"));\n"
	"		var ta = el(\"textarea\"); ta.placeholder = \"On the guide page press Ctrl+A, Ctrl+C, then paste here (Ctrl+V)\";\n"
	"		var ub = el(\"button\", \"sm\", \"Use this text\"); ub.style.marginTop = \"6px\";\n"
	"		ub.onclick = function () {\n"
	"			var v = ta.value.replace(/\\r\\n?/g, \"\\n\");\n"
	"			if (v.length < 200) { say(\"That text looks too short.\", \"err\"); return; }\n"
	"			S.guide = { game: \"\", title: \"Pasted text\", author: \"\", platform: \"\", text: v }; renderGuide(); updateSave(); say(\"\");\n"
	"		};\n"
	"		det.appendChild(ta); det.appendChild(ub); c.appendChild(det);\n"
	"	}\n"
	"\n"
	"	/* ---------- systems and ROMs (from the page's own index) ---------- */\n"
	"	function whenIndex() { return loaded ? Promise.resolve() : loadIndex(); }\n"
	"	function loadSystems() {\n"
	"		say(\"Loading game list...\");\n"
	"		whenIndex().then(function () {\n"
	"			S.systems = items.filter(function (e) { return e.d && dirOf(e.p) === \"Roms\" && e.n[0] !== \".\"; })\n"
	"				.map(function (e) { return { folder: e.n, tag: tagOf(e.n) }; })\n"
	"				.sort(function (a, b) { return a.folder.toLowerCase() < b.folder.toLowerCase() ? -1 : 1; });\n"
	"			var sel = $(\"gdsys\"); sel.textContent = \"\";\n"
	"			S.systems.forEach(function (s) { var o = el(\"option\", \"\", s.folder); o.value = s.folder; sel.appendChild(o); });\n"
	"			say(\"\");\n"
	"			pickSystem((S.sys && S.sys.folder) || guess() || (S.systems[0] && S.systems[0].folder), true, true);   // keeps the system and game already chosen\n"
	"		}).catch(function (e) { say(\"Error: \" + e.message, \"err\"); });\n"
	"	}\n"
	"	function guess() {\n"
	"		var g = S.guide; if (!g || !g.platform) return null;\n"
	"		var c = PLAT[g.platform] || [g.platform.toUpperCase()];\n"
	"		for (var i = 0; i < S.systems.length; i++) if (c.indexOf(S.systems[i].tag.toUpperCase()) >= 0) return S.systems[i].folder;\n"
	"		return null;\n"
	"	}\n"
	"	function pickSystem(folder, auto, keep) {\n"
	"		var prev = keep ? S.rom : null;\n"
	"		S.sys = S.systems.filter(function (s) { return s.folder === folder; })[0] || null;\n"
	"		S.files = []; S.have = {}; S.rom = null;\n"
	"		if (S.sys) {\n"
	"			$(\"gdsys\").value = S.sys.folder;\n"
	"			var dir = \"Roms/\" + S.sys.folder, gdir = \"Guides/\" + S.sys.tag;\n"
	"			items.forEach(function (e) {\n"
	"				if (e.d || e.al) return;\n"
	"				var par = dirOf(e.p);\n"
	"				if (par === dir && e.n[0] !== \".\" && !SKIP_EXT.test(e.n)) S.files.push(e.n);\n"
	"				else if (par === gdir) S.have[e.n.toLowerCase()] = 1;\n"
	"			});\n"
	"			S.files.sort(function (a, b) { return a.toLowerCase() < b.toLowerCase() ? -1 : 1; });\n"
	"			if (prev && S.files.indexOf(prev) >= 0) S.rom = prev;\n"
	"		}\n"
	"		renderList(auto);\n"
	"	}\n"
	"	function matches() {\n"
	"		var toks = norm($(\"gdq\").value).split(\" \").filter(Boolean);\n"
	"		if (!toks.length) return S.files;\n"
	"		return S.files.filter(function (f) { var n = \" \" + norm(romBase(f)) + \" \"; return toks.every(function (t) { return n.indexOf(t) >= 0; }); });\n"
	"	}\n"
	"	function renderList(auto) {\n"
	"		var L = $(\"gdlist\"); L.textContent = \"\";\n"
	"		if (!S.sys) { L.appendChild(el(\"div\", \"note\", \"No game folders found.\")); updateSave(); return; }\n"
	"		var m = matches();\n"
	"		if (auto === true && m.length === 1 && S.guide) S.rom = m[0];\n"
	"		if (S.rom && m.indexOf(S.rom) < 0) S.rom = null;\n"
	"		if (!m.length) L.appendChild(el(\"div\", \"empty\", S.files.length ? \"No game matches the filter.\" : \"No games in this folder.\"));\n"
	"		m.slice(0, 300).forEach(function (f) {\n"
	"			var base = romBase(f), on = f === S.rom;\n"
	"			var row = el(\"div\", \"row\" + (on ? \" sel\" : \"\"));\n"
	"			var nm = el(\"div\", \"name\"), w = el(\"div\");\n"
	"			w.appendChild(el(\"b\", \"\", base));\n"
	"			if (S.have[(base + \".txt\").toLowerCase()]) w.appendChild(el(\"small\", \"\", \"✓ already has a guide\"));\n"
	"			nm.appendChild(w); row.appendChild(nm);\n"
	"			var act = el(\"div\", \"act\"); act.appendChild(sBtn(on ? \"SELECTED\" : \"SELECT\", on ? \"\" : \"add\", function () { S.rom = f; renderList(); }));\n"
	"			row.appendChild(act);\n"
	"			nm.onclick = function () { S.rom = f; renderList(); };\n"
	"			L.appendChild(row);\n"
	"		});\n"
	"		if (m.length > 300) L.appendChild(el(\"div\", \"note\", \"Showing the first 300. Use the filter.\"));\n"
	"		updateSave();\n"
	"		var s = L.querySelector(\".sel\"); if (s && auto === true) s.scrollIntoView({ block: \"nearest\" });\n"
	"	}\n"
	"	function updateSave() {\n"
	"		$(\"gddest\").textContent = S.rom && S.sys ? \"Will be saved as Guides/\" + S.sys.tag + \"/\" + romBase(S.rom) + \".txt\" : \"Pick a game to see where the guide will be saved.\";\n"
	"		$(\"gdsave\").disabled = !(S.guide && S.rom && S.sys);\n"
	"	}\n"
	"	function search() {\n"
	"		var q = $(\"gdq\").value.trim();\n"
	"		if (S.rom) q = clean(romBase(S.rom));\n"
	"		if (!q && S.guide) q = S.guide.game;\n"
	"		try { localStorage.setItem(\"gdSel\", JSON.stringify({ sys: S.sys && S.sys.folder, rom: S.rom, q: $(\"gdq\").value, t: Date.now() })); } catch (e) { }   // a second tab (bookmarklet fallback) restores this choice\n"
	"		window.open(GF + \"/search?game=\" + encodeURIComponent(q), \"_blank\");   // keeps window.opener: the bookmarklet answers in this same tab\n"
	"	}\n"
	"\n"
	"	/* ---------- save ---------- */\n"
	"	function safeName(s) { return s.replace(/[\\\\\\/:*?\"<>|\\u0000-\\u001f]/g, \" \").replace(/\\s+/g, \" \").trim(); }\n"
	"	function save() {\n"
	"		if (!(S.guide && S.rom && S.sys)) return;\n"
	"		var tag = S.sys.tag, base = romBase(S.rom), name = base + \".txt\";\n"
	"		if (S.have[name.toLowerCase()]) {\n"
	"			if (!confirm(\"There is already a guide for this game.\\n\\nOK = replace it\\nCancel = keep it and save this one with another name\")) {\n"
	"				var tt = (S.guide.title || \"guide\").replace(/\\s+by\\s+[^()]*$/i, \"\");\n"
	"				var extra = safeName((S.guide.author ? S.guide.author + \" - \" : \"\") + tt).slice(0, 70);\n"
	"				name = base + \" - \" + extra + \".txt\";\n"
	"				if (S.have[name.toLowerCase()] && !confirm(\"\\\"\" + name + \"\\\" already exists. Replace it?\")) return;\n"
	"			}\n"
	"		}\n"
	"		var text = S.guide.text.replace(/\\r\\n?/g, \"\\n\");\n"
	"		if (text.slice(-1) !== \"\\n\") text += \"\\n\";\n"
	"		var blob = new Blob([text], { type: \"text/plain;charset=utf-8\" });\n"
	"		if (blob.size > MAX_BYTES) { say(\"The guide is larger than 8 MB; the console cannot open it.\", \"err\"); return; }\n"
	"		$(\"gdsave\").disabled = true; say(\"Saving...\");\n"
	"		var ok = function () { }, mk = function (p) { return api(\"/api/mkdir\", { path: p }, { method: \"POST\" }).then(ok, ok); };\n"
	"		mk(\"Guides\").then(function () { return mk(\"Guides/\" + tag); }).then(function () {\n"
	"			return fetch(\"/api/upload?path=\" + encodeURIComponent(\"Guides/\" + tag) + \"&name=\" + encodeURIComponent(name), { method: \"POST\", body: blob });\n"
	"		}).then(function (r) {\n"
	"			return r.json().then(function (j) { if (!r.ok || j.error) throw new Error(j.error || \"Upload failed\"); });\n"
	"		}).then(function () {\n"
	"			say(\"Saved: Guides/\" + tag + \"/\" + name, \"ok\");\n"
	"			toast(\"Guide saved\");\n"
	"			S.guide = null; S.rom = null;\n"
	"			return loadIndex(true).then(function () { renderGuide(); pickSystem(S.sys && S.sys.folder); });\n"
	"		}).catch(function (e) { say(\"Error: \" + e.message, \"err\"); updateSave(); });\n"
	"	}\n"
	"\n"
	"	/* ---------- receiving a guide from the bookmarklet ---------- */\n"
	"	window.addEventListener(\"message\", function (e) {\n"
	"		var d = e.data;\n"
	"		if (e.origin !== GF || !d || d.type !== \"maxui-guide\" || typeof d.text !== \"string\") return;\n"
	"		try { e.source.postMessage({ type: \"maxui-ack\" }, e.origin); } catch (x) { }\n"
	"		if (S.guide && S.guide.url && S.guide.url === d.url) return;   // the bookmarklet repeats the message until it is acknowledged\n"
	"		var text = d.text.replace(/\\r\\n?/g, \"\\n\");\n"
	"		if (text.length < 200) { open(); say(\"The page did not contain a guide.\", \"err\"); return; }\n"
	"		S.guide = { game: String(d.game || \"\"), title: String(d.title || \"\"), author: String(d.author || \"\"), platform: String(d.platform || \"\"), url: String(d.url || \"\"), text: text };\n"
	"		// the user already picked a system / game before searching: keep that choice, only the guide is new\n"
	"		var fresh = !S.sys || (!S.rom && !$(\"gdq\").value.trim());\n"
	"		if (fresh) { S.sys = null; open(); $(\"gdq\").value = clean(S.guide.game); }\n"
	"		else { $(\"gm\").classList.add(\"on\"); say(\"\"); renderGuide(); if (S.systems.length) renderList(); else loadSystems(); }\n"
	"		if (document.hidden) {   // the guide arrived while the user is on the GameFAQs tab\n"
	"			var t0 = document.title.replace(/^\\u25cf Guide received - /, \"\");\n"
	"			document.title = \"\\u25cf Guide received - \" + t0;\n"
	"			var back = function () { if (!document.hidden) { document.title = t0; document.removeEventListener(\"visibilitychange\", back); } };\n"
	"			document.addEventListener(\"visibilitychange\", back);\n"
	"		}\n"
	"	});\n"
	"\n"
	"	/* ---------- start ---------- */\n"
	"	function init() {\n"
	"		var hb = document.querySelector(\".hbtns\"), b = el(\"button\", \"tab\", \"Guides\");\n"
	"		if (!window.name) window.name = \"maxui_guides\";   // lets the bookmarklet reuse this tab when it cannot reach it through window.opener\n"
	"		b.id = \"gdopen\"; b.onclick = open;\n"
	"		if (hb) hb.insertBefore(b, hb.firstChild); else { b.style.cssText = \"position:fixed;right:14px;top:14px;z-index:8\"; document.body.appendChild(b); }\n"
	"		$(\"gdclose\").onclick = close;\n"
	"		$(\"gdsys\").onchange = function () { pickSystem(this.value); };\n"
	"		$(\"gdq\").oninput = function () { renderList(); };\n"
	"		$(\"gdsearch\").onclick = search;\n"
	"		$(\"gdsave\").onclick = save;\n"
	"		document.addEventListener(\"keydown\", function (e) { if (e.key === \"Escape\" && $(\"gm\").classList.contains(\"on\")) close(); });\n"
	"		if (location.hash === \"#guide\") {\n"
	"			try {   // opened by the bookmarklet in a new tab: restore what was chosen in the first tab\n"
	"				var v = JSON.parse(localStorage.getItem(\"gdSel\") || \"null\");\n"
	"				if (v && Date.now() - v.t < 2 * 3600 * 1000 && v.sys) { S.sys = { folder: v.sys, tag: \"\" }; S.rom = v.rom || null; $(\"gdq\").value = v.q || \"\"; }\n"
	"			} catch (e) { }\n"
	"			open(); say(\"Waiting for the guide from GameFAQs...\");\n"
	"		}\n"
	"	}\n"
	"	if (document.readyState === \"loading\") document.addEventListener(\"DOMContentLoaded\", init); else init();\n"
	"})();\n"
	"</script>\n"
	"<!--GD-END-->\n"
	"</body></html>\n";
const size_t index_html_len = sizeof(index_html) - 1;
