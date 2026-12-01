#include <stdio.h>
#include <stdlib.h>
#include <msettings.h>
#include <sys/types.h>
#include <dirent.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/wait.h>
#include <signal.h>
#include <strings.h>
#include <string.h>
#pragma weak dlopen
#pragma weak dlsym
#include <sys/stat.h>
#include <time.h>
#include "defines.h"
#include "api.h"
#include "utils.h"
#include "navsound.h"
#include "cheatfiles.h"

// el Wi-Fi encendido por el usuario se recuerda en la SD (independiente de los ajustes del sistema)
#define WIFI_FLAG_PATH SHARED_USERDATA_PATH "/wifi_on"
static int Hc_isOn(void); // modo RA (inicio con perfil de RetroAchievements, casual)

///////////////////////////////////////

typedef struct Array {
	int count;
	int capacity;
	void** items;
} Array;

static Array* Array_new(void) {
	Array* self = malloc(sizeof(Array));
	self->count = 0;
	self->capacity = 8;
	self->items = malloc(sizeof(void*) * self->capacity);
	return self;
}
static void Array_push(Array* self, void* item) {
	if (self->count>=self->capacity) {
		self->capacity *= 2;
		self->items = realloc(self->items, sizeof(void*) * self->capacity);
	}
	self->items[self->count++] = item;
}
static void Array_unshift(Array* self, void* item) {
	if (self->count==0) return Array_push(self, item);
	Array_push(self, NULL); // ensures we have enough capacity
	for (int i=self->count-2; i>=0; i--) {
		self->items[i+1] = self->items[i];
	}
	self->items[0] = item;
}
static void* Array_pop(Array* self) {
	if (self->count==0) return NULL;
	return self->items[--self->count];
}
static void Array_reverse(Array* self) {
	int end = self->count-1;
	int mid = self->count/2;
	for (int i=0; i<mid; i++) {
		void* item = self->items[i];
		self->items[i] = self->items[end-i];
		self->items[end-i] = item;
	}
}
static void Array_free(Array* self) {
	free(self->items); 
	free(self);
}

static int StringArray_indexOf(Array* self, char* str) {
	for (int i=0; i<self->count; i++) {
		if (exactMatch(self->items[i], str)) return i;
	}
	return -1;
}
static void StringArray_free(Array* self) {
	for (int i=0; i<self->count; i++) {
		free(self->items[i]);
	}
	Array_free(self);
}

///////////////////////////////////////

typedef struct Hash {
	Array* keys;
	Array* values;
} Hash; // not really a hash

static Hash* Hash_new(void) {
	Hash* self = malloc(sizeof(Hash));
	self->keys = Array_new();
	self->values = Array_new();
	return self;
}
static void Hash_free(Hash* self) {
	StringArray_free(self->keys);
	StringArray_free(self->values);
	free(self);
}
static void Hash_set(Hash* self, char* key, char* value) {
	Array_push(self->keys, strdup(key));
	Array_push(self->values, strdup(value));
}
static char* Hash_get(Hash* self, char* key) {
	int i = StringArray_indexOf(self->keys, key);
	if (i==-1) return NULL;
	return self->values->items[i];
}

///////////////////////////////////////

enum EntryType {
	ENTRY_DIR,
	ENTRY_PAK,
	ENTRY_ROM,
};
typedef struct Entry {
	char* path;
	char* name;
	char* unique;
	int type;
	int alpha; // index in parent Directory's alphas Array, which points to the index of an Entry in its entries Array :sweat_smile:
} Entry;

static Entry* Entry_new(char* path, int type) {
	char display_name[256];
	getDisplayName(path, display_name);
	Entry* self = malloc(sizeof(Entry));
	self->path = strdup(path);
	self->name = strdup(display_name);
	self->unique = NULL;
	self->type = type;
	self->alpha = 0;
	return self;
}
static void Entry_free(Entry* self) {
	free(self->path);
	free(self->name);
	if (self->unique) free(self->unique);
	free(self);
}

static int EntryArray_indexOf(Array* self, char* path) {
	for (int i=0; i<self->count; i++) {
		Entry* entry = self->items[i];
		if (exactMatch(entry->path, path)) return i;
	}
	return -1;
}
static int EntryArray_sortEntry(const void* a, const void* b) {
	Entry* item1 = *(Entry**)a;
	Entry* item2 = *(Entry**)b;
	return strcasecmp(item1->name, item2->name);
}
static void EntryArray_sort(Array* self) {
	qsort(self->items, self->count, sizeof(void*), EntryArray_sortEntry);
}

static void EntryArray_free(Array* self) {
	for (int i=0; i<self->count; i++) {
		Entry_free(self->items[i]);
	}
	Array_free(self);
}

///////////////////////////////////////

#define INT_ARRAY_MAX 27
typedef struct IntArray {
	int count;
	int items[INT_ARRAY_MAX];
} IntArray;
static IntArray* IntArray_new(void) {
	IntArray* self = malloc(sizeof(IntArray));
	self->count = 0;
	memset(self->items, 0, sizeof(int) * INT_ARRAY_MAX);
	return self;
}
static void IntArray_push(IntArray* self, int i) {
	self->items[self->count++] = i;
}
static void IntArray_free(IntArray* self) {
	free(self);
}

///////////////////////////////////////

typedef struct Directory {
	char* path;
	char* name;
	Array* entries;
	IntArray* alphas;
	// rendering
	int selected;
	int start;
	int end;
	// live refresh: signature of the folder contents when it was built / last seen
	uint64_t sig;
	uint64_t pend;
} Directory;

static int getIndexChar(char* str) {
	char i = 0;
	char c = tolower(str[0]);
	if (c>='a' && c<='z') i = (c-'a')+1;
	return i;
}

// como GFX_truncateText, pero si el nombre termina en "(ETIQUETA)" y no cabe, se recorta el nombre y la etiqueta queda al final:
// "Teenage Mutant Ninja Turtles (GBA)" -> "Teenage Mutant Ninja Tur...(GBA)"
static int GFX_truncateKeepTag(TTF_Font* fnt, const char* in, char* out, int max_width, int padding) {
	int w = GFX_truncateText(fnt, in, out, max_width, padding);
	size_t n = strlen(in);
	const char* lp = strrchr(in, '(');
	if (!lp || lp==in || n==0 || in[n-1]!=')' || !strcmp(out, in)) return w;
	char tag[64];
	snprintf(tag, sizeof(tag), "%s", lp);
	char base[256];
	size_t bl = (size_t)(lp - in);
	if (bl>sizeof(base)-1) bl = sizeof(base) - 1;
	memcpy(base, in, bl);
	base[bl] = '\0';
	while (bl>0 && base[bl-1]==' ') base[--bl] = '\0';
	int tw = 0, sw = 0;
	TTF_SizeUTF8(fnt, tag, &tw, NULL);
	TTF_SizeUTF8(fnt, " ", &sw, NULL);
	if (max_width - tw - sw <= padding) return w; // no hay espacio ni para un nombre recortado
	char bout[256];
	GFX_truncateText(fnt, base, bout, max_width - tw - sw, padding);
	size_t ol = strlen(bout);
	if (ol>=3 && !strcmp(bout + ol - 3, "...")) snprintf(out, 256, "%s%s", bout, tag);
	else snprintf(out, 256, "%s %s", bout, tag);
	int ow = 0;
	TTF_SizeUTF8(fnt, out, &ow, NULL);
	return ow + padding;
}

static void getUniqueName(Entry* entry, char* out_name) {
	char* filename = strrchr(entry->path, '/')+1;
	char emu_tag[256];
	getEmuName(entry->path, emu_tag);
	
	char *tmp;
	strcpy(out_name, entry->name);
	tmp = out_name + strlen(out_name);
	strcpy(tmp, " (");
	tmp = out_name + strlen(out_name);
	strcpy(tmp, emu_tag);
	tmp = out_name + strlen(out_name);
	strcpy(tmp, ")");
}

static void Directory_index(Directory* self) {
	int is_collection = prefixMatch(COLLECTIONS_PATH, self->path);
	int skip_index = exactMatch(FAUX_RECENT_PATH, self->path) || is_collection; // not alphabetized
	
	Hash* map = NULL;
	char map_path[256];
	sprintf(map_path, "%s/map.txt", is_collection ? COLLECTIONS_PATH : self->path);
	if (exists(map_path)) {
		FILE* file = fopen(map_path, "r");
		if (file) {
			map = Hash_new();
			char line[256];
			while (fgets(line,256,file)!=NULL) {
				normalizeNewline(line);
				trimTrailingNewlines(line);
				if (strlen(line)==0) continue; // skip empty lines

				char* tmp = strchr(line,'\t');
				if (tmp) {
					tmp[0] = '\0';
					char* key = line;
					char* value = tmp+1;
					Hash_set(map, key, value);
				}
			}
			fclose(file);
			
			int resort = 0;
			int filter = 0;
			for (int i=0; i<self->entries->count; i++) {
				Entry* entry = self->entries->items[i];
				char* filename = strrchr(entry->path, '/')+1;
				char* alias = Hash_get(map, filename);
				if (alias) {
					free(entry->name);
					entry->name = strdup(alias);
					resort = 1;
					if (!filter && hide(entry->name)) filter = 1;
				}
			}
			
			if (filter) {
				Array* entries = Array_new();
				for (int i=0; i<self->entries->count; i++) {
					Entry* entry = self->entries->items[i];
					if (hide(entry->name)) {
						Entry_free(entry);
					}
					else {
						Array_push(entries, entry);
					}
				}
				Array_free(self->entries); // not EntryArray_free because we've just moved the entries from the original to the filtered one!
				self->entries = entries;
			}
			if (resort) EntryArray_sort(self->entries);
		}
	}
	
	// colecciones: cada juego se muestra con su nombre (map.txt de su propia carpeta, p. ej. arcade) y la etiqueta de su sistema
	if (is_collection && suffixMatch(".txt", self->path)) {
		char last_dir[256] = "";
		Hash* dmap = NULL;
		for (int i=0; i<self->entries->count; i++) {
			Entry* entry = self->entries->items[i];
			char* slash = strrchr(entry->path, '/');
			if (!slash) continue;
			char dir[256];
			int dl = (int)(slash - entry->path);
			if (dl>(int)sizeof(dir)-1) dl = (int)sizeof(dir) - 1;
			memcpy(dir, entry->path, dl);
			dir[dl] = '\0';
			if (strcmp(dir, last_dir)) {
				if (dmap) { Hash_free(dmap); dmap = NULL; }
				snprintf(last_dir, sizeof(last_dir), "%s", dir);
				char mp[300];
				snprintf(mp, sizeof(mp), "%s/map.txt", dir);
				FILE* mf = exists(mp) ? fopen(mp, "r") : NULL;
				if (mf) {
					dmap = Hash_new();
					char ln[256];
					while (fgets(ln, sizeof(ln), mf)) {
						normalizeNewline(ln);
						trimTrailingNewlines(ln);
						char* tb = strchr(ln, '\t');
						if (!tb || ln[0]=='\0') continue;
						tb[0] = '\0';
						Hash_set(dmap, ln, tb + 1);
					}
					fclose(mf);
				}
			}
			char* filename = slash + 1;
			// el map.txt de Collections (si existe) manda; si no, el de la carpeta del juego
			char* alias = (map ? Hash_get(map, filename) : NULL);
			if (!alias && dmap) alias = Hash_get(dmap, filename);
			char tag[256];
			getEmuName(entry->path, tag);
			char shown[512];
			snprintf(shown, sizeof(shown), "%s (%s)", alias ? alias : entry->name, tag);
			free(entry->name);
			entry->name = strdup(shown);
		}
		if (dmap) Hash_free(dmap);
	}

	Entry* prior = NULL;
	int alpha = -1;
	int index = 0;
	for (int i=0; i<self->entries->count; i++) {
		Entry* entry = self->entries->items[i];
		if (map && !(is_collection && suffixMatch(".txt", self->path))) { // en una colección el alias ya se aplicó arriba junto con la etiqueta
			char* filename = strrchr(entry->path, '/')+1;
			char* alias = Hash_get(map, filename);
			if (alias) {
				free(entry->name);
				entry->name = strdup(alias);
			}
		}
		
		if (prior!=NULL && exactMatch(prior->name, entry->name)) {
			if (prior->unique) free(prior->unique);
			if (entry->unique) free(entry->unique);
			
			char* prior_filename = strrchr(prior->path, '/')+1;
			char* entry_filename = strrchr(entry->path, '/')+1;
			if (exactMatch(prior_filename, entry_filename)) {
				char prior_unique[256];
				char entry_unique[256];
				getUniqueName(prior, prior_unique);
				getUniqueName(entry, entry_unique);
				
				prior->unique = strdup(prior_unique);
				entry->unique = strdup(entry_unique);
			}
			else {
				prior->unique = strdup(prior_filename);
				entry->unique = strdup(entry_filename);
			}
		}

		if (!skip_index) {
			int a = getIndexChar(entry->name);
			if (a!=alpha) {
				index = self->alphas->count;
				IntArray_push(self->alphas, i);
				alpha = a;
			}
			entry->alpha = index;
		}
		
		prior = entry;
	}
	
	if (map) Hash_free(map);
}

static Array* getRoot(void);
static Array* getRecents(void);
static Array* getCollection(char* path);
static Array* getDiscs(char* path);
static Array* getEntries(char* path);

static int isConsoleDir(char* path);

static uint64_t Sig_mix(uint64_t h, const void* data, size_t len) {
	const unsigned char* p = data;
	while (len--) { h ^= *p++; h *= 1099511628211ULL; }
	return h;
}
static uint64_t Sig_stat(uint64_t h, const char* path) {
	struct stat sb;
	if (stat(path, &sb)!=0) return Sig_mix(h, "-", 1);
	long long v[2] = { (long long)sb.st_mtim.tv_sec, (long long)sb.st_mtim.tv_nsec };
	return Sig_mix(h, v, sizeof(v));
}
// Cheap signature of what a folder list shows: modification times of the folders involved.
// Adding or removing an entry changes the mtime of the folder that contains it.
static uint64_t Dir_sig(char* path) {
	uint64_t h = 1469598103934665603ULL;
	if (exactMatch(path, FAUX_RECENT_PATH)) return h;
	if (exactMatch(path, SDCARD_PATH)) {
		h = Sig_stat(h, ROMS_PATH);
		h = Sig_stat(h, COLLECTIONS_PATH);
		DIR* dh = opendir(ROMS_PATH);
		if (dh) {
			struct dirent* dp;
			char full[512];
			while ((dp = readdir(dh))!=NULL) {
				if (hide(dp->d_name) || dp->d_type!=DT_DIR) continue;
				snprintf(full, sizeof(full), "%s/%s", ROMS_PATH, dp->d_name);
				h = Sig_mix(h, dp->d_name, strlen(dp->d_name));
				h = Sig_stat(h, full);
			}
			closedir(dh);
		}
		return h;
	}
	if (suffixMatch(".txt", path) || suffixMatch(".m3u", path)) {
		struct stat sb;
		return stat(path, &sb)==0 ? h : 0;
	}
	h = Sig_stat(h, path);
	if (isConsoleDir(path)) { // collated folders: "Game Boy (GB)" also shows the siblings with the same prefix
		char collated[256];
		snprintf(collated, sizeof(collated), "%s", path);
		char* tmp = strrchr(collated, '(');
		if (tmp) {
			tmp[1] = '\0';
			DIR* dh = opendir(ROMS_PATH);
			if (dh) {
				struct dirent* dp;
				char full[512];
				while ((dp = readdir(dh))!=NULL) {
					if (hide(dp->d_name) || dp->d_type!=DT_DIR) continue;
					snprintf(full, sizeof(full), "%s/%s", ROMS_PATH, dp->d_name);
					if (!prefixMatch(collated, full)) continue;
					h = Sig_mix(h, dp->d_name, strlen(dp->d_name));
					h = Sig_stat(h, full);
				}
				closedir(dh);
			}
		}
	}
	return h;
}

static Directory* Directory_new(char* path, int selected) {
	char display_name[256];
	getDisplayName(path, display_name);
	
	Directory* self = malloc(sizeof(Directory));
	self->sig = Dir_sig(path); // before reading the folder: a change during the read is picked up by the next check
	self->pend = self->sig;
	self->path = strdup(path);
	self->name = strdup(display_name);
	if (exactMatch(path, SDCARD_PATH)) {
		self->entries = getRoot();
	}
	else if (exactMatch(path, FAUX_RECENT_PATH)) {
		self->entries = getRecents();
	}
	else if (!exactMatch(path, COLLECTIONS_PATH) && prefixMatch(COLLECTIONS_PATH, path) && suffixMatch(".txt", path)) {
		self->entries = getCollection(path);
	}
	else if (suffixMatch(".m3u", path)) {
		self->entries = getDiscs(path);
	}
	else {
		self->entries = getEntries(path);
	}
	self->alphas = IntArray_new();
	self->selected = selected;
	Directory_index(self);
	return self;
}
static void Directory_free(Directory* self) {
	free(self->path);
	free(self->name);
	EntryArray_free(self->entries);
	IntArray_free(self->alphas);
	free(self);
}

static void DirectoryArray_pop(Array* self) {
	Directory_free(Array_pop(self));
}
static void DirectoryArray_free(Array* self) {
	for (int i=0; i<self->count; i++) {
		Directory_free(self->items[i]);
	}
	Array_free(self);
}

///////////////////////////////////////

typedef struct Recent {
	char* path; // NOTE: this is without the SDCARD_PATH prefix!
	char* alias;
	int available;
} Recent;
 // yiiikes
static char* recent_alias = NULL;

static int hasEmu(char* emu_name);
static Recent* Recent_new(char* path, char* alias) {
	Recent* self = malloc(sizeof(Recent));

	char sd_path[256]; // only need to get emu name
	sprintf(sd_path, "%s%s", SDCARD_PATH, path);

	char emu_name[256];
	getEmuName(sd_path, emu_name);
	
	self->path = strdup(path);
	self->alias = alias ? strdup(alias) : NULL;
	self->available = hasEmu(emu_name);
	return self;
}
static void Recent_free(Recent* self) {
	free(self->path);
	if (self->alias) free(self->alias);
	free(self);
}

static int RecentArray_indexOf(Array* self, char* str) {
	for (int i=0; i<self->count; i++) {
		Recent* item = self->items[i];
		if (exactMatch(item->path, str)) return i;
	}
	return -1;
}
static void RecentArray_free(Array* self) {
	for (int i=0; i<self->count; i++) {
		Recent_free(self->items[i]);
	}
	Array_free(self);
}

///////////////////////////////////////

static Directory* top;
static Array* stack; // DirectoryArray
static Array* recents; // RecentArray

static int quit = 0;
static int sw_force_slot = -1;
static int sw_saves = 0;
static int sw_slot = 0;
static int can_resume = 0;
static int should_resume = 0; // set to 1 on BTN_RESUME but only if can_resume==1
static int simple_mode = 0;
static char slot_path[256];

static int restore_depth = -1;
static int restore_relative = -1;
static int restore_selected = 0;
static char restore_path[256] = "";
static int restore_start = 0;
static int restore_end = 0;

///////////////////////////////////////

#define MAX_RECENTS 24 // a multiple of all menu rows
static void saveRecents(void) {
	FILE* file = fopen(RECENT_PATH, "w");
	if (file) {
		for (int i=0; i<recents->count; i++) {
			Recent* recent = recents->items[i];
			fputs(recent->path, file);
			if (recent->alias) {
				fputs("\t", file);
				fputs(recent->alias, file);
			}
			putc('\n', file);
		}
		fclose(file);
	}
}
static void addRecent(char* path, char* alias) {
	path += strlen(SDCARD_PATH); // makes paths platform agnostic
	int id = RecentArray_indexOf(recents, path);
	if (id==-1) { // add
		while (recents->count>=MAX_RECENTS) {
			Recent_free(Array_pop(recents));
		}
		Array_unshift(recents, Recent_new(path, alias));
	}
	else if (id>0) { // bump to top
		for (int i=id; i>0; i--) {
			void* tmp = recents->items[i-1];
			recents->items[i-1] = recents->items[i];
			recents->items[i] = tmp;
		}
	}
	saveRecents();
}

static int hasEmu(char* emu_name) {
	char pak_path[256];
	sprintf(pak_path, "%s/Emus/%s.pak/launch.sh", PAKS_PATH, emu_name);
	if (exists(pak_path)) return 1;

	sprintf(pak_path, "%s/Emus/%s/%s.pak/launch.sh", SDCARD_PATH, PLATFORM, emu_name);
	return exists(pak_path);
}
static int hasCue(char* dir_path, char* cue_path) { // NOTE: dir_path not rom_path
	char* tmp = strrchr(dir_path, '/') + 1; // folder name
	sprintf(cue_path, "%s/%s.cue", dir_path, tmp);
	return exists(cue_path);
}
static int hasM3u(char* rom_path, char* m3u_path) { // NOTE: rom_path not dir_path
	char* tmp;
	
	strcpy(m3u_path, rom_path);
	tmp = strrchr(m3u_path, '/') + 1;
	tmp[0] = '\0';
	
	// path to parent directory
	char base_path[256];
	strcpy(base_path, m3u_path);
	
	tmp = strrchr(m3u_path, '/');
	tmp[0] = '\0';
	
	// get parent directory name
	char dir_name[256];
	tmp = strrchr(m3u_path, '/');
	strcpy(dir_name, tmp);
	
	// dir_name is also our m3u file name
	tmp = m3u_path + strlen(m3u_path); 
	strcpy(tmp, dir_name);

	// add extension
	tmp = m3u_path + strlen(m3u_path);
	strcpy(tmp, ".m3u");
	
	return exists(m3u_path);
}

static int hasRecents(void) {
	LOG_info("hasRecents %s\n", RECENT_PATH);
	int has = 0;

	// se puede llamar varias veces (p. ej. al volver al inicio): empezar de cero
	for (int i=0; i<recents->count; i++) Recent_free(recents->items[i]);
	recents->count = 0;
	
	Array* parent_paths = Array_new();
	if (exists(CHANGE_DISC_PATH)) {
		char sd_path[256];
		getFile(CHANGE_DISC_PATH, sd_path, 256);
		if (exists(sd_path)) {
			char* disc_path = sd_path + strlen(SDCARD_PATH); // makes path platform agnostic
			Recent* recent = Recent_new(disc_path, NULL);
			if (recent->available) has += 1;
			Array_push(recents, recent);
		
			char parent_path[256];
			strcpy(parent_path, disc_path);
			char* tmp = strrchr(parent_path, '/') + 1;
			tmp[0] = '\0';
			Array_push(parent_paths, strdup(parent_path));
		}
		unlink(CHANGE_DISC_PATH);
	}
	
	FILE* file = fopen(RECENT_PATH, "r"); // newest at top
	if (file) {
		char line[256];
		while (fgets(line,256,file)!=NULL) {
			normalizeNewline(line);
			trimTrailingNewlines(line);
			if (strlen(line)==0) continue; // skip empty lines
			
			// LOG_info("line: %s\n", line);
			
			char* path = line;
			char* alias = NULL;
			char* tmp = strchr(line,'\t');
			if (tmp) {
				tmp[0] = '\0';
				alias = tmp+1;
			}
			
			char sd_path[256];
			sprintf(sd_path, "%s%s", SDCARD_PATH, path);
			if (exists(sd_path)) {
				if (recents->count<MAX_RECENTS) {
					// this logic replaces an existing disc from a multi-disc game with the last used
					char m3u_path[256];
					if (hasM3u(sd_path, m3u_path)) { // TODO: this might tank launch speed
						char parent_path[256];
						strcpy(parent_path, path);
						char* tmp = strrchr(parent_path, '/') + 1;
						tmp[0] = '\0';
						
						int found = 0;
						for (int i=0; i<parent_paths->count; i++) {
							char* path = parent_paths->items[i];
							if (prefixMatch(path, parent_path)) {
								found = 1;
								break;
							}
						}
						if (found) continue;
						
						Array_push(parent_paths, strdup(parent_path));
					}
					
					// LOG_info("path:%s alias:%s\n", path, alias);
					
					Recent* recent = Recent_new(path, alias);
					if (recent->available) has += 1;
					Array_push(recents, recent);
				}
			}
		}
		fclose(file);
	}
	
	saveRecents();
	
	StringArray_free(parent_paths);
	return has>0;
}
static int hasCollections(void) {
	int has = 0;
	if (!exists(COLLECTIONS_PATH)) return has;
	
	DIR *dh = opendir(COLLECTIONS_PATH);
	struct dirent *dp;
	while((dp = readdir(dh)) != NULL) {
		if (hide(dp->d_name)) continue;
		has = 1;
		break;
	}
	closedir(dh);
	return has;
}
static int hasRoms(char* dir_name) {
	int has = 0;
	char emu_name[256];
	char rom_path[256];

	getEmuName(dir_name, emu_name);
	
	// check for emu pak
	if (!hasEmu(emu_name)) return has;
	
	// check for at least one non-hidden file (we're going to assume it's a rom)
	sprintf(rom_path, "%s/%s/", ROMS_PATH, dir_name);
	DIR *dh = opendir(rom_path);
	if (dh!=NULL) {
		struct dirent *dp;
		while((dp = readdir(dh)) != NULL) {
			if (hide(dp->d_name)) continue;
			has = 1;
			break;
		}
		closedir(dh);
	}
	// if (!has) printf("No roms for %s!\n", dir_name);
	return has;
}
// ---- Game Boy Advance DS (GBADS): sin carpeta de juegos propia ----
// Lista, bajo "Game Boy Advance DS", los juegos de la carpeta (GBA) que GBA DS soporta (los que tienen perfil de segunda pantalla).
// gba-ds --sync-stubs crea en Roms/Game Boy Advance DS (GBADS)/ un archivito "<juego>.gds" por juego (con la ruta del ROM real);
// el ROM no se copia ni se mueve. Las partidas, estados y capturas siguen separados: GBA en el suyo, GBADS en el suyo.
static int GBADS_isTag(const char* name, const char* tag) { // "Nombre (TAG)" o solo "TAG"
	size_t n = strlen(name), t = strlen(tag);
	if (n==t) return !strcmp(name, tag);
	return n>t+2 && name[n-1]==')' && !strncmp(name+n-1-t, tag, t) && name[n-2-t]=='(';
}
static void GBADS_sync(int only_if_missing) {
	char exe[512];
	sprintf(exe, "%s/Emus/GBADS.pak/gba-ds", PAKS_PATH);
	if (!exists(exe)) sprintf(exe, "%s/Emus/%s/GBADS.pak/gba-ds", SDCARD_PATH, PLATFORM);
	if (!exists(exe)) return;

	char gba[1024] = "";
	char stub[512] = "";
	char prefix[16] = ""; // el numero de orden de la carpeta GBA ("11) "): la de GBADS queda a su lado
	DIR* dh = opendir(ROMS_PATH);
	if (!dh) return;
	struct dirent* dp;
	while ((dp = readdir(dh)) != NULL) {
		if (hide(dp->d_name)) continue;
		if (dp->d_type!=DT_DIR) continue;
		if (GBADS_isTag(dp->d_name, "GBA")) {
			size_t len = strlen(gba);
			if (len + strlen(ROMS_PATH) + strlen(dp->d_name) + 3 < sizeof(gba)) sprintf(gba + len, "%s%s/%s", len ? ":" : "", ROMS_PATH, dp->d_name);
			if (!prefix[0]) { // "11) Game Boy Advance (GBA)" -> "11) "
				const char* q = dp->d_name;
				while (*q>='0' && *q<='9') q++;
				if (q>dp->d_name && q-dp->d_name<=6 && *q==')') {
					q++;
					while (*q==' ') q++;
					snprintf(prefix, sizeof(prefix), "%.*s", (int)(q-dp->d_name), dp->d_name);
				}
			}
		}
		else if (GBADS_isTag(dp->d_name, "GBADS")) sprintf(stub, "%s/%s", ROMS_PATH, dp->d_name);
	}
	closedir(dh);
	if (!gba[0]) return; // sin carpeta GBA no hay nada que listar

	char want[512]; // "11) Game Boy Advance DS (GBADS)", junto a "11) Game Boy Advance (GBA)"
	sprintf(want, "%s/%sGame Boy Advance DS (GBADS)", ROMS_PATH, prefix);
	if (!stub[0]) { // la primera vez: la carpeta (solo guardara los archivitos)
		strcpy(stub, want);
		mkdir(stub, 0777);
	}
	else if (strcmp(stub, want) && !exists(want) && rename(stub, want)==0) strcpy(stub, want); // la de una version anterior, sin el numero
	if (only_if_missing) { // en el inicio solo si nunca se ha sincronizado; al abrir la lista siempre
		char stamp[600];
		sprintf(stamp, "%s/.gbads_sync", stub);
		if (exists(stamp)) return;
	}
	pid_t pid = fork();
	if (pid==0) {
		int fd = open("/dev/null", O_RDWR);
		if (fd>=0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd>2) close(fd); }
		execl(exe, "gba-ds", "--sync-stubs", gba, stub, (char*)NULL);
		_exit(1);
	}
	if (pid>0) waitpid(pid, NULL, 0);
}
static void GBADS_syncOpened(char* path) { // al abrir la carpeta de consola "... (GBADS)"
	char* name = strrchr(path, '/');
	if (name && isConsoleDir(path) && GBADS_isTag(name+1, "GBADS")) GBADS_sync(0);
}

static Array* getRoot(void) {
	GBADS_sync(1);
	Array* root = Array_new();
	
	if (!Hc_isOn() && hasRecents()) Array_push(root, Entry_new(FAUX_RECENT_PATH, ENTRY_DIR));
	
	Array* entries = Array_new();
	DIR* dh = opendir(ROMS_PATH);
	if (dh!=NULL) {
		struct dirent *dp;
		char* tmp;
		char full_path[256];
		sprintf(full_path, "%s/", ROMS_PATH);
		tmp = full_path + strlen(full_path);
		Array* emus = Array_new();
		while((dp = readdir(dh)) != NULL) {
			if (hide(dp->d_name)) continue;
			if (hasRoms(dp->d_name)) {
				strcpy(tmp, dp->d_name);
				Array_push(emus, Entry_new(full_path, ENTRY_DIR));
			}
		}
		EntryArray_sort(emus);
		Entry* prev_entry = NULL;
		for (int i=0; i<emus->count; i++) {
			Entry* entry = emus->items[i];
			if (prev_entry!=NULL) {
				if (exactMatch(prev_entry->name, entry->name)) {
					Entry_free(entry);
					continue;
				}
			}
			Array_push(entries, entry);
			prev_entry = entry;
		}
		Array_free(emus); // just free the array part, entries now owns emus entries
		closedir(dh);
	}
	
	// copied/modded from Directory_index
	// we don't support hidden remaps here
	char map_path[256];
	sprintf(map_path, "%s/map.txt", ROMS_PATH);
	if (entries->count>0 && exists(map_path)) {
		FILE* file = fopen(map_path, "r");
		if (file) {
			Hash* map = Hash_new();
			char line[256];
			while (fgets(line,256,file)!=NULL) {
				normalizeNewline(line);
				trimTrailingNewlines(line);
				if (strlen(line)==0) continue; // skip empty lines

				char* tmp = strchr(line,'\t');
				if (tmp) {
					tmp[0] = '\0';
					char* key = line;
					char* value = tmp+1;
					Hash_set(map, key, value);
				}
			}
			fclose(file);
			
			int resort = 0;
			for (int i=0; i<entries->count; i++) {
				Entry* entry = entries->items[i];
				char* filename = strrchr(entry->path, '/')+1;
				char* alias = Hash_get(map, filename);
				if (alias) {
					free(entry->name);
					entry->name = strdup(alias);
					resort = 1;
				}
			} 
			if (resort) EntryArray_sort(entries);
			Hash_free(map);
		}
	}
	
	if (hasCollections()) {
		if (entries->count) Array_push(root, Entry_new(COLLECTIONS_PATH, ENTRY_DIR));
		else { // no visible systems, promote collections to root
			dh = opendir(COLLECTIONS_PATH);
			if (dh!=NULL) {
				struct dirent *dp;
				char* tmp;
				char full_path[256];
				sprintf(full_path, "%s/", COLLECTIONS_PATH);
				tmp = full_path + strlen(full_path);
				Array* collections = Array_new();
				while((dp = readdir(dh)) != NULL) {
					if (hide(dp->d_name)) continue;
					strcpy(tmp, dp->d_name);
					Array_push(collections, Entry_new(full_path, ENTRY_DIR)); // yes, collections are fake directories
				}
				EntryArray_sort(collections);
				for (int i=0; i<collections->count; i++) {
					Array_push(entries, collections->items[i]);
				}
				Array_free(collections); // just free the array part, entries now owns collections entries
				closedir(dh);
			}
		}
	}
	
	// add systems to root
	for (int i=0; i<entries->count; i++) {
		Array_push(root, entries->items[i]);
	}
	Array_free(entries); // root now owns entries' entries
	
	char* tools_path = SDCARD_PATH "/Tools/" PLATFORM;
	if (exists(tools_path) && !simple_mode) Array_push(root, Entry_new(tools_path, ENTRY_DIR));
	
	return root;
}
static Array* getRecents(void) {
	Array* entries = Array_new();
	for (int i=0; i<recents->count; i++) {
		if (entries->count>=8) break; // game switcher: máximo 8
		Recent* recent = recents->items[i];
		if (!recent->available) continue;
		
		char sd_path[256];
		sprintf(sd_path, "%s%s", SDCARD_PATH, recent->path);
		int type = suffixMatch(".pak", sd_path) ? ENTRY_PAK : ENTRY_ROM; // ???
		Entry* entry = Entry_new(sd_path, type);
		if (recent->alias) {
			free(entry->name);
			entry->name = strdup(recent->alias);
		}
		Array_push(entries, entry);
	}
	return entries;
}
static Array* getCollection(char* path) {
	Array* entries = Array_new();
	FILE* file = fopen(path, "r");
	if (file) {
		char line[256];
		while (fgets(line,256,file)!=NULL) {
			normalizeNewline(line);
			trimTrailingNewlines(line);
			if (strlen(line)==0) continue; // skip empty lines
			
			char sd_path[256];
			sprintf(sd_path, "%s%s", SDCARD_PATH, line);
			if (exists(sd_path)) {
				int type = suffixMatch(".pak", sd_path) ? ENTRY_PAK : ENTRY_ROM; // ???
				Array_push(entries, Entry_new(sd_path, type));
				
				// char emu_name[256];
				// getEmuName(sd_path, emu_name);
				// if (hasEmu(emu_name)) {
					// Array_push(entries, Entry_new(sd_path, ENTRY_ROM));
				// }
			}
		}
		fclose(file);
	}
	return entries;
}
static Array* getDiscs(char* path){
	
	// TODO: does path have SDCARD_PATH prefix?
	
	Array* entries = Array_new();
	
	char base_path[256];
	strcpy(base_path, path);
	char* tmp = strrchr(base_path, '/') + 1;
	tmp[0] = '\0';
	
	// TODO: limit number of discs supported (to 9?)
	FILE* file = fopen(path, "r");
	if (file) {
		char line[256];
		int disc = 0;
		while (fgets(line,256,file)!=NULL) {
			normalizeNewline(line);
			trimTrailingNewlines(line);
			if (strlen(line)==0) continue; // skip empty lines
			
			char disc_path[256];
			sprintf(disc_path, "%s%s", base_path, line);
						
			if (exists(disc_path)) {
				disc += 1;
				Entry* entry = Entry_new(disc_path, ENTRY_ROM);
				free(entry->name);
				char name[16];
				sprintf(name, "Disc %i", disc);
				entry->name = strdup(name);
				Array_push(entries, entry);
			}
		}
		fclose(file);
	}
	return entries;
}
static int getFirstDisc(char* m3u_path, char* disc_path) { // based on getDiscs() natch
	int found = 0;

	char base_path[256];
	strcpy(base_path, m3u_path);
	char* tmp = strrchr(base_path, '/') + 1;
	tmp[0] = '\0';
	
	FILE* file = fopen(m3u_path, "r");
	if (file) {
		char line[256];
		while (fgets(line,256,file)!=NULL) {
			normalizeNewline(line);
			trimTrailingNewlines(line);
			if (strlen(line)==0) continue; // skip empty lines
			
			sprintf(disc_path, "%s%s", base_path, line);
						
			if (exists(disc_path)) found = 1;
			break;
		}
		fclose(file);
	}
	return found;
}

static int hasExtCI(char* name, char* ext) {
	size_t n = strlen(name);
	size_t e = strlen(ext);
	return n>e && strcasecmp(name + n - e, ext)==0;
}

static int addSfcEntries(Array* entries, char* path, int depth) {
	int found = 0;
	DIR* dh = opendir(path);
	if (!dh) return 0;
	struct dirent* dp;
	while ((dp = readdir(dh))!=NULL) {
		if (hide(dp->d_name)) continue;
		char full_path[256];
		snprintf(full_path, sizeof(full_path), "%s/%s", path, dp->d_name);
		if (dp->d_type==DT_DIR) {
			if (depth>0 && !suffixMatch(".pak", dp->d_name)) found += addSfcEntries(entries, full_path, depth-1);
		}
		else if (hasExtCI(dp->d_name, ".sfc")) {
			if (entries) Array_push(entries, Entry_new(full_path, ENTRY_ROM));
			found++;
		}
	}
	closedir(dh);
	return found;
}

static void addEntries(Array* entries, char* path) {
	DIR *dh = opendir(path);
	if (dh!=NULL) {
		struct dirent *dp;
		char* tmp;
		char full_path[256];
		sprintf(full_path, "%s/", path);
		tmp = full_path + strlen(full_path);
		while((dp = readdir(dh)) != NULL) {
			if (hide(dp->d_name)) continue;
			strcpy(tmp, dp->d_name);
			int is_dir = dp->d_type==DT_DIR;
			int type;
			if (!is_dir && hasExtCI(dp->d_name, ".pcm")) continue;
			if (is_dir && !suffixMatch(".pak", dp->d_name) && addSfcEntries(NULL, full_path, 3)>0) {
				addSfcEntries(entries, full_path, 3);
				continue;
			}
			if (is_dir) {
				// TODO: this should make sure launch.sh exists
				if (suffixMatch(".pak", dp->d_name)) {
					type = ENTRY_PAK;
				}
				else {
					type = ENTRY_DIR;
				}
			}
			else {
				if (prefixMatch(COLLECTIONS_PATH, full_path)) {
					type = ENTRY_DIR; // :shrug:
				}
				else {
					type = ENTRY_ROM;
				}
			}
			Array_push(entries, Entry_new(full_path, type));
		}
		closedir(dh);
	}
}

static int isConsoleDir(char* path) {
	char* tmp;
	char parent_dir[256];
	strcpy(parent_dir, path);
	tmp = strrchr(parent_dir, '/');
	tmp[0] = '\0';
	
	return exactMatch(parent_dir, ROMS_PATH);
}

static Array* getEntries(char* path){
	GBADS_syncOpened(path);
	Array* entries = Array_new();

	if (isConsoleDir(path)) { // top-level console folder, might collate
		char collated_path[256];
		strcpy(collated_path, path);
		char* tmp = strrchr(collated_path, '(');
		// 1 because we want to keep the opening parenthesis to avoid collating "Game Boy Color" and "Game Boy Advance" into "Game Boy"
		// but conditional so we can continue to support a bare tag name as a folder name
		if (tmp) tmp[1] = '\0'; 
		
		DIR *dh = opendir(ROMS_PATH);
		if (dh!=NULL) {
			struct dirent *dp;
			char full_path[256];
			sprintf(full_path, "%s/", ROMS_PATH);
			tmp = full_path + strlen(full_path);
			// while loop so we can collate paths, see above
			while((dp = readdir(dh)) != NULL) {
				if (hide(dp->d_name)) continue;
				if (dp->d_type!=DT_DIR) continue;
				strcpy(tmp, dp->d_name);
			
				if (!prefixMatch(collated_path, full_path)) continue;
				addEntries(entries, full_path);
			}
			closedir(dh);
		}
	}
	else addEntries(entries, path); // just a subfolder
	
	EntryArray_sort(entries);
	return entries;
}

///////////////////////////////////////

extern int GFX_transitionOn(void); // api.c
extern void GFX_transitionSet(int on);
extern void GFX_transitionInRequest(void);
extern void GFX_transitionOut(void);
extern void GFX_transitionOutHold(void);
extern void GFX_transitionHold(int ms);
static void queueNext(char* cmd) {
	LOG_info("cmd: %s\n", cmd);
	putFile("/tmp/next", cmd);
	GFX_transitionOutHold(); // el Home (o el Game Switcher) se cubre de negro, partiendo del ultimo cuadro mostrado, y ya no se vuelve a mostrar
	quit = 1;
}

// based on https://stackoverflow.com/a/31775567/145965
static int replaceString(char *line, const char *search, const char *replace) {
   char *sp; // start of pattern
   if ((sp = strstr(line, search)) == NULL) {
      return 0;
   }
   int count = 1;
   int sLen = strlen(search);
   int rLen = strlen(replace);
   if (sLen > rLen) {
      // move from right to left
      char *src = sp + sLen;
      char *dst = sp + rLen;
      while((*dst = *src) != '\0') { dst++; src++; }
   } else if (sLen < rLen) {
      // move from left to right
      int tLen = strlen(sp) - sLen;
      char *stop = sp + rLen;
      char *src = sp + sLen + tLen;
      char *dst = sp + rLen + tLen;
      while(dst >= stop) { *dst = *src; dst--; src--; }
   }
   memcpy(sp, replace, rLen);
   count += replaceString(sp + rLen, search, replace);
   return count;
}
static char* escapeSingleQuotes(char* str) {
	// why not call replaceString directly?
	// call points require the modified string be returned
	// but replaceString is recursive and depends on its
	// own return value (but does it need to?)
	replaceString(str, "'", "'\\''");
	return str;
}

///////////////////////////////////////

static void readyResumePath(char* rom_path, int type) {
	char* tmp;
	can_resume = 0;
	char path[256];
	strcpy(path, rom_path);
	
	if (!prefixMatch(ROMS_PATH, path)) return;
	
	char auto_path[256];
	if (type==ENTRY_DIR) {
		if (!hasCue(path, auto_path)) { // no cue?
			tmp = strrchr(auto_path, '.') + 1; // extension
			strcpy(tmp, "m3u"); // replace with m3u
			if (!exists(auto_path)) return; // no m3u
		}
		strcpy(path, auto_path); // cue or m3u if one exists
	}
	
	if (!suffixMatch(".m3u", path)) {
		char m3u_path[256];
		if (hasM3u(path, m3u_path)) {
			// change path to m3u path
			strcpy(path, m3u_path);
		}
	}
	
	char emu_name[256];
	getEmuName(path, emu_name);
	
	char rom_file[256];
	tmp = strrchr(path, '/') + 1;
	strcpy(rom_file, tmp);
	
	sprintf(slot_path, "%s/.minui/%s/%s.txt", SHARED_USERDATA_PATH, emu_name, rom_file); // /.userdata/.minui/<EMU>/<romname>.ext.txt
	
	can_resume = exists(slot_path);
}
static void readyResume(Entry* entry) {
	readyResumePath(entry->path, entry->type);
}

static void saveLast(char* path);
static void loadLast(void);

static int autoResume(void) {
	// NOTE: bypasses recents

	if (!exists(AUTO_RESUME_PATH)) return 0;
	
	char path[256];
	getFile(AUTO_RESUME_PATH, path, 256);
	unlink(AUTO_RESUME_PATH);
	sync();
	
	// make sure rom still exists
	char sd_path[256];
	sprintf(sd_path, "%s%s", SDCARD_PATH, path);
	if (!exists(sd_path)) return 0;
	
	// make sure emu still exists
	char emu_name[256];
	getEmuName(sd_path, emu_name);
	
	char emu_path[256];
	getEmuPath(emu_name, emu_path);
	
	if (!exists(emu_path)) return 0;
	
	// putFile(LAST_PATH, FAUX_RECENT_PATH); // saveLast() will crash here because top is NULL
	
	char cmd[256];
	sprintf(cmd, "'%s' '%s'", escapeSingleQuotes(emu_path), escapeSingleQuotes(sd_path));
	putInt(RESUME_SLOT_PATH, AUTO_RESUME_SLOT);
	queueNext(cmd);
	return 1;
}

static void openPak(char* path) {
	// NOTE: escapeSingleQuotes() modifies the passed string 
	// so we need to save the path before we call that
	if (prefixMatch(ROMS_PATH, path)) {
		addRecent(path, NULL);
	}
	saveLast(path);
	
	char cmd[256];
	sprintf(cmd, "'%s/launch.sh'", escapeSingleQuotes(path));
	queueNext(cmd);
}
static void openRom(char* path, char* last) {
	unlink("/tmp/resume_explicit");
	LOG_info("openRom(%s,%s)\n", path, last);
	
	char sd_path[256];
	strcpy(sd_path, path);
	
	char m3u_path[256];
	int has_m3u = hasM3u(sd_path, m3u_path);
	
	char recent_path[256];
	strcpy(recent_path, has_m3u ? m3u_path : sd_path);
	
	if (has_m3u && suffixMatch(".m3u", sd_path)) {
		getFirstDisc(m3u_path, sd_path);
	}

	char emu_name[256];
	getEmuName(sd_path, emu_name);
	int use_auto = 0;
	char auto_txt[256] = {0};
	if (has_m3u) {
		char* m3u_file = strrchr(m3u_path, '/') + 1;
		sprintf(auto_txt, "%s/.minui/%s/%s.%d.txt", SHARED_USERDATA_PATH, emu_name, m3u_file, AUTO_RESUME_SLOT);
		use_auto = exists(auto_txt);
	}
	if (sw_force_slot>=0) {
	should_resume = 0;
	char slot[16];
	sprintf(slot, "%d", sw_force_slot);
	putFile(RESUME_SLOT_PATH, slot);
	putFile("/tmp/resume_explicit", "1");

	if (has_m3u) {
		char rom_file[256];
		strcpy(rom_file, strrchr(m3u_path, '/') + 1);
		char disc_path_path[256];
		sprintf(disc_path_path, "%s/.minui/%s/%s.%s.txt", SHARED_USERDATA_PATH, emu_name, rom_file, slot);
		if (exists(disc_path_path)) {
			char disc_path[256];
			getFile(disc_path_path, disc_path, 256);
			if (disc_path[0]=='/') strcpy(sd_path, disc_path);
			else {
				strcpy(sd_path, m3u_path);
				char* tmp = strrchr(sd_path, '/') + 1;
				strcpy(tmp, disc_path);
			}
		}
	}
}
	else if (use_auto) {
		should_resume = 0;
		putInt(RESUME_SLOT_PATH, AUTO_RESUME_SLOT);

		char disc_path[256];
		getFile(auto_txt, disc_path, 256);
		char resolved[256];
		if (disc_path[0]=='/') strcpy(resolved, disc_path); // absoluta
		else { // relativa a la carpeta del m3u
			strcpy(resolved, m3u_path);
			char* tmp = strrchr(resolved, '/') + 1;
			strcpy(tmp, disc_path);
		}
		if (exists(resolved)) strcpy(sd_path, resolved);
	}
	else if (should_resume) {
		char slot[16];
		getFile(slot_path, slot, 16);
		putFile(RESUME_SLOT_PATH, slot);
		should_resume = 0;

		if (has_m3u) {
			char rom_file[256];
			strcpy(rom_file, strrchr(m3u_path, '/') + 1);
			
			// get disc for state
			char disc_path_path[256];
			sprintf(disc_path_path, "%s/.minui/%s/%s.%s.txt", SHARED_USERDATA_PATH, emu_name, rom_file, slot); // /.userdata/arm-480/.minui/<EMU>/<romname>.ext.0.txt

			if (exists(disc_path_path)) {
				// switch to disc path
				char disc_path[256];
				getFile(disc_path_path, disc_path, 256);
				if (disc_path[0]=='/') strcpy(sd_path, disc_path); // absolute
				else { // relative
					strcpy(sd_path, m3u_path);
					char* tmp = strrchr(sd_path, '/') + 1;
					strcpy(tmp, disc_path);
				}
			}
		}
	}
	else putInt(RESUME_SLOT_PATH,8); // resume hidden default state
	
	char emu_path[256];
	getEmuPath(emu_name, emu_path);
	
	// NOTE: escapeSingleQuotes() modifies the passed string 
	// so we need to save the path before we call that
	addRecent(recent_path, recent_alias); // yiiikes
	saveLast(last==NULL ? sd_path : last);
	
	char cmd[256];
	sprintf(cmd, "'%s' '%s'", escapeSingleQuotes(emu_path), escapeSingleQuotes(sd_path));
	queueNext(cmd);
}
static void openDirectory(char* path, int auto_launch) {
	char auto_path[256];
	if (hasCue(path, auto_path) && auto_launch) {
		openRom(auto_path, path);
		return;
	}

	char m3u_path[256];
	strcpy(m3u_path, auto_path);
	char* tmp = strrchr(m3u_path, '.') + 1; // extension
	strcpy(tmp, "m3u"); // replace with m3u
	if (exists(m3u_path) && auto_launch) {
		auto_path[0] = '\0';
		if (getFirstDisc(m3u_path, auto_path)) {
			openRom(auto_path, path);
			return;
		}
		// TODO: doesn't handle empty m3u files
	}
	
	int selected = 0;
	int start = selected;
	int end = 0;
	if (top && top->entries->count>0) {
		if (restore_depth==stack->count && top->selected==restore_relative && exactMatch(restore_path, path)) {
			selected = restore_selected;
			start = restore_start;
			end = restore_end;
		}
	}
	
	top = Directory_new(path, selected);
	if (selected>=top->entries->count || start>=top->entries->count) { selected = 0; start = 0; end = 0; top->selected = 0; }
	top->start = start;
	top->end = end ? end : ((top->entries->count<MAIN_ROW_COUNT) ? top->entries->count : MAIN_ROW_COUNT);

	Array_push(stack, top);
}
static void closeDirectory(void) {
	snprintf(restore_path, sizeof(restore_path), "%s", top->path);
	restore_selected = top->selected;
	restore_start = top->start;
	restore_end = top->end;
	DirectoryArray_pop(stack);
	restore_depth = stack->count;
	top = stack->items[stack->count-1];
	restore_relative = top->selected;
}

// Live refresh of the open folders. A folder is rebuilt only after its signature changed and stayed
// the same for one more check (so a copy in progress is not shown half done).
static unsigned long dir_next_check = 0;
static int dir_force = 0;

static int Dir_exists(char* path) {
	if (exactMatch(path, SDCARD_PATH) || exactMatch(path, FAUX_RECENT_PATH)) return 1;
	return exists(path);
}

static void Dir_rebuild(Directory* d) {
	char sel_path[MAX_PATH] = "";
	int old_selected = d->selected;
	int old_start = d->start;
	if (d->entries->count>0 && d->selected>=0 && d->selected<d->entries->count) {
		Entry* e = d->entries->items[d->selected];
		snprintf(sel_path, sizeof(sel_path), "%s", e->path);
	}
	Directory* n = Directory_new(d->path, 0);
	free(d->name);
	EntryArray_free(d->entries);
	IntArray_free(d->alphas);
	d->name = n->name;
	d->entries = n->entries;
	d->alphas = n->alphas;
	d->sig = n->sig;
	d->pend = n->sig;
	free(n->path);
	free(n);

	int count = d->entries->count;
	int sel = -1;
	if (sel_path[0]) {
		for (int i=0; i<count; i++) {
			if (exactMatch(((Entry*)d->entries->items[i])->path, sel_path)) { sel = i; break; }
		}
	}
	if (sel<0) sel = old_selected;
	if (sel>=count) sel = count-1;
	if (sel<0) sel = 0;
	d->selected = sel;
	int start = old_start;
	if (start>sel) start = sel;
	if (start+MAIN_ROW_COUNT<=sel) start = sel - MAIN_ROW_COUNT + 1;
	if (start>count-MAIN_ROW_COUNT) start = count-MAIN_ROW_COUNT;
	if (start<0) start = 0;
	d->start = start;
	d->end = (count<start+MAIN_ROW_COUNT) ? count : start+MAIN_ROW_COUNT;
}

// returns 1 if something visible changed
static int Dir_liveRefresh(int force) {
	unsigned long now = SDL_GetTicks();
	int changed = 0;
	if (dir_force) force = 1;
	dir_force = 0;
	if (!force && now<dir_next_check) return 0;
	dir_next_check = now + 2000;
	for (int i=0; i<stack->count; i++) {
		Directory* d = stack->items[i];
		if (!Dir_exists(d->path)) {
			while (stack->count>i) DirectoryArray_pop(stack);
			top = stack->items[stack->count-1];
			restore_depth = -1;
			return 1;
		}
		if (exactMatch(d->path, FAUX_RECENT_PATH)) continue;
		uint64_t s = Dir_sig(d->path);
		if (s==d->sig) { d->pend = s; continue; }
		if (!force && s!=d->pend) { d->pend = s; continue; }
		Dir_rebuild(d);
		changed = 1;
	}
	return changed;
}

static void Entry_open(Entry* self) {
	recent_alias = self->name;  // yiiikes
	if (self->type==ENTRY_ROM) {
		char *last = NULL;
		if (prefixMatch(COLLECTIONS_PATH, top->path)) {
			char* tmp;
			char filename[256];
			
			tmp = strrchr(self->path, '/');
			if (tmp) strcpy(filename, tmp+1);
			
			char last_path[256];
			sprintf(last_path, "%s/%s", top->path, filename);
			last = last_path;
		}
		openRom(self->path, last);
	}
	else if (self->type==ENTRY_PAK) {
		openPak(self->path);
	}
	else if (self->type==ENTRY_DIR) {
		openDirectory(self->path, 1);
	}
}

///////////////////////////////////////

static void saveLast(char* path) {
	// special case for recently played
	if (exactMatch(top->path, FAUX_RECENT_PATH)) {
		// NOTE: that we don't have to save the file because
		// your most recently played game will always be at
		// the top which is also the default selection
		path = FAUX_RECENT_PATH;
	}
	putFile(LAST_PATH, path);
}
static void loadLast(void) { // call after loading root directory
	if (!exists(LAST_PATH)) return;

	char last_path[256];
	getFile(LAST_PATH, last_path, 256);
	
	char full_path[256];
	strcpy(full_path, last_path);
	
	char* tmp;
	char filename[256];
	tmp = strrchr(last_path, '/');
	if (tmp) strcpy(filename, tmp);
	
	Array* last = Array_new();
	while (!exactMatch(last_path, SDCARD_PATH)) {
		Array_push(last, strdup(last_path));
		
		char* slash = strrchr(last_path, '/');
		last_path[(slash-last_path)] = '\0';
	}
	
	while (last->count>0) {
		char* path = Array_pop(last);
		if (!exactMatch(path, ROMS_PATH)) { // romsDir is effectively root as far as restoring state after a game
			char collated_path[256];
			collated_path[0] = '\0';
			if (suffixMatch(")", path) && isConsoleDir(path)) {
				strcpy(collated_path, path);
				tmp = strrchr(collated_path, '(');
				if (tmp) tmp[1] = '\0'; // 1 because we want to keep the opening parenthesis to avoid collating "Game Boy Color" and "Game Boy Advance" into "Game Boy"
			}
			
			for (int i=0; i<top->entries->count; i++) {
				Entry* entry = top->entries->items[i];
			
				// NOTE: strlen() is required for collated_path, '\0' wasn't reading as NULL for some reason
				if (exactMatch(entry->path, path) || (strlen(collated_path) && prefixMatch(collated_path, entry->path)) || (prefixMatch(COLLECTIONS_PATH, full_path) && suffixMatch(filename, entry->path))) {
					top->selected = i;
					if (i>=top->end) {
						top->start = i;
						top->end = top->start + MAIN_ROW_COUNT;
						if (top->end>top->entries->count) {
							top->end = top->entries->count;
							top->start = top->end - MAIN_ROW_COUNT;
						}
					}
					if (last->count==0 && !exactMatch(entry->path, FAUX_RECENT_PATH) && !(!exactMatch(entry->path, COLLECTIONS_PATH) && prefixMatch(COLLECTIONS_PATH, entry->path))) break; // don't show contents of auto-launch dirs
				
					if (entry->type==ENTRY_DIR) {
						openDirectory(entry->path, 0);
						break;
					}
				}
			}
		}
		free(path); // we took ownership when we popped it
	}
	
	StringArray_free(last);
}

///////////////////////////////////////

static void Menu_init(void) {
	stack = Array_new(); // array of open Directories
	recents = Array_new();

	openDirectory(SDCARD_PATH, 0);

	// si hay juegos recientes, aterrizar siempre en el switcher
	Array* root = top->entries;
	if (Hc_isOn()) {
		// modo RA: el primer arranque del sistema muestra el inicio de Hc_run; al volver de un juego se aterriza en el switcher
		if (exists("/tmp/minui_ra_started") && hasRecents()) openDirectory(FAUX_RECENT_PATH, 0);
		putFile("/tmp/minui_ra_started", "1");
	}
	else if (root->count>0 && exactMatch(((Entry*)root->items[0])->path, FAUX_RECENT_PATH)) {
		openDirectory(FAUX_RECENT_PATH, 0);
	}
	else loadLast(); // sin recientes: comportamiento de siempre
}
static void Menu_quit(void) {
	RecentArray_free(recents);
	DirectoryArray_free(stack);
}
///////////////////////////////////////

#define SW_WINDOW_RADIUS 4
#define SW_PAGINATION_HEIGHT 6
#define SW_SLOT_COUNT 8
#define SW_STATE_COUNT 9
#define SW_AUTO_INDEX 8
#define SW_ROWS 4

#define SW_TAG_PICO "P8-NATIVE"   // AJUSTAR: la etiqueta entre paréntesis de tu carpeta de Pico-8
#define SW_TAG_NDS  "NDS"    // AJUSTAR: la de tu carpeta de Nintendo DS
#define SW_TAG_GBADS "GBADS" // AJUSTAR: la de tu carpeta de GBA DS (GBADS.pak)
#define GBADS_STATES SHARED_USERDATA_PATH "/GBADS" // estados, capturas y trucos de GBADS: <juego>.slotN.state(.bmp), .auto.state(.bmp), .game.bmp, .cheats

enum { SW_PLAY, SW_SAVES, SW_CHEATS, SW_ACH, SW_SPLORE };
static int sw_option = 0;   // posición en la lista visible
static int sw_confirm = 0;
static int sw_sopt = 0;
static int sw_del = 0;
static int sw_count = 4;
static int sw_ids[4] = { SW_PLAY, SW_SAVES, SW_CHEATS, SW_ACH };

// 1 si el emulador del juego es un core de minarch
static int Switcher_usesMinarch(Entry* entry) {
	static char last_path[256] = {0};
	static int last_value = 1;
	if (exactMatch(last_path, entry->path)) return last_value;

	int uses = 1; // desconocido: comportamiento normal
	char emu_name[256];
	getEmuName(entry->path, emu_name);

	char pak_path[256];
	sprintf(pak_path, "%s/Emus/%s.pak/launch.sh", PAKS_PATH, emu_name);
	if (!exists(pak_path)) sprintf(pak_path, "%s/Emus/%s/%s.pak/launch.sh", SDCARD_PATH, PLATFORM, emu_name);
	if (exists(pak_path)) {
		char* script = allocFile(pak_path);
		if (script) {
			uses = strstr(script, "minarch")!=NULL;
			free(script);
		}
	}
	strncpy(last_path, entry->path, 255);
	last_value = uses;
	return uses;
}

static int Switcher_isPico(Entry* entry) {
	char emu_name[256];
	getEmuName(entry->path, emu_name);
	return exactMatch(emu_name, SW_TAG_PICO);
}

static int Switcher_isNds(Entry* entry) {
	char emu_name[256];
	getEmuName(entry->path, emu_name);
	return exactMatch(emu_name, SW_TAG_NDS);
}

static int Switcher_isGbads(Entry* entry) {
	char emu_name[256];
	getEmuName(entry->path, emu_name);
	return exactMatch(emu_name, SW_TAG_GBADS);
}

// GBADS: ruta de un archivo del juego (n = 1..8 slot, AUTO_RESUME_SLOT = autoguardado); ext: "bmp" o NULL
static void Switcher_gbadsPath(Entry* entry, int n, const char* ext, char* out) {
	char base[256];
	char* file = strrchr(entry->path, '/') + 1;
	strcpy(base, file);
	char* dot = strrchr(base, '.');
	if (dot) *dot = '\0';
	if (n==AUTO_RESUME_SLOT) sprintf(out, "%s/%s.auto.state%s%s", GBADS_STATES, base, ext ? "." : "", ext ? ext : "");
	else sprintf(out, "%s/%s.slot%d.state%s%s", GBADS_STATES, base, n, ext ? "." : "", ext ? ext : "");
}

// Splore se lanza con un .sh (launch.sh de Pico-8): no tiene estados
static int Switcher_isSplore(Entry* entry) {
	if (!Switcher_isPico(entry)) return 0;
	char* file = strrchr(entry->path, '/') + 1;
	size_t n = strlen(file);
	return n>=3 && strcasecmp(file+n-3, ".sh")==0;
}

static int Switcher_hasStates(Entry* entry) {
	return Switcher_usesMinarch(entry) || Switcher_isNds(entry) || Switcher_isGbads(entry) || (Switcher_isPico(entry) && !Switcher_isSplore(entry));
}

// estados de Pico-8: los guarda overlay.so en SHARED_USERDATA_PATH/P8-NATIVE/<cartucho>.state1..8, .state.auto y su .bmp
static void Switcher_p8Path(Entry* entry, int n, const char* ext, char* out) {
	char* file = strrchr(entry->path, '/') + 1;
	if (n==AUTO_RESUME_SLOT) sprintf(out, "%s/%s/%s.state.auto%s%s", SHARED_USERDATA_PATH, SW_TAG_PICO, file, ext ? "." : "", ext ? ext : "");
	else sprintf(out, "%s/%s/%s.state%d%s%s", SHARED_USERDATA_PATH, SW_TAG_PICO, file, n, ext ? "." : "", ext ? ext : "");
}

// Pico-8: el juego tiene autoguardado? (si no, la primera opcion es "Open" y se ve la caratula del cartucho)
static int Switcher_p8HasAuto(Entry* entry) {
	char p[300];
	Switcher_p8Path(entry, AUTO_RESUME_SLOT, NULL, p);
	return exists(p);
}

static void Switcher_refreshItems(Entry* entry) {
	if (Switcher_isSplore(entry)) {
		sw_count = 1;
		sw_ids[0] = SW_PLAY;
	}
	else if (Switcher_isPico(entry)) {
		sw_count = 3;
		sw_ids[0] = SW_PLAY; sw_ids[1] = SW_SAVES; sw_ids[2] = SW_SPLORE;
	}
	else if (Switcher_hasStates(entry)) {
		sw_count = 0;
		sw_ids[sw_count++] = SW_PLAY; sw_ids[sw_count++] = SW_SAVES; sw_ids[sw_count++] = SW_CHEATS;
		if (Switcher_usesMinarch(entry) || Switcher_isGbads(entry)) sw_ids[sw_count++] = SW_ACH; // NDS (drastic) no tiene RetroAchievements
	}
	else {
		sw_count = 1;
		sw_ids[0] = SW_PLAY;
	}
	if (sw_option>=sw_count) sw_option = 0;
}

// miniatura de emuladores standalone
static int Switcher_standalonePath(Entry* entry, char* out) {
	char emu_name[256];
	getEmuName(entry->path, emu_name);
	char* file = strrchr(entry->path, '/') + 1;

	if (exactMatch(emu_name, SW_TAG_PICO)) {
		if (suffixMatch(".png", file)) { // el cartucho es su propia imagen
			strcpy(out, entry->path);
			return 1;
		}
		sprintf(out, RES_PATH "/splore.png"); // Splore y cualquier .sh
		return exists(out);
	}

	if (exactMatch(emu_name, SW_TAG_NDS)) {
		char base[256];
		strcpy(base, file);
		char* dot = strrchr(base, '.');
		if (dot) *dot = '\0';

		// el savestate más reciente (slots 0-9)
		time_t newest = 0;
		int found = 0;
		for (int n=0; n<=9; n++) {
			char path[256];
			sprintf(path, "%s/Saves/NDS/Savestates/%s_%d.bmp", SDCARD_PATH, base, n);
			struct stat st;
			if (stat(path, &st)==0 && (!found || st.st_mtime>newest)) {
				newest = st.st_mtime;
				strcpy(out, path);
				found = 1;
			}
		}
		return found;
	}
	if (exactMatch(emu_name, SW_TAG_GBADS)) {
		// el autoguardado; sin él, el slot más reciente; sin ellos, la captura del juego
		Switcher_gbadsPath(entry, AUTO_RESUME_SLOT, "bmp", out);
		if (exists(out)) return 1;
		time_t newest = 0;
		int found = 0;
		for (int n=1; n<=8; n++) {
			char path[512];
			Switcher_gbadsPath(entry, n, "bmp", path);
			struct stat st;
			if (stat(path, &st)==0 && (!found || st.st_mtime>newest)) {
				newest = st.st_mtime;
				strcpy(out, path);
				found = 1;
			}
		}
		if (found) return 1;
		char base[256];
		strcpy(base, file);
		char* dot = strrchr(base, '.');
		if (dot) *dot = '\0';
		sprintf(out, "%s/%s.game.bmp", GBADS_STATES, base);
		return exists(out);
	}
	return 0;
}

// ruta de la captura de una entrada; devuelve 0 si no hay
static int Switcher_bmpPath(Entry* entry, char* out) {
	if (entry->type!=ENTRY_ROM || !prefixMatch(ROMS_PATH, entry->path)) return 0;
	if (Switcher_isPico(entry)) { // la captura del autoguardado; sin ella, la imagen del cartucho
		Switcher_p8Path(entry, AUTO_RESUME_SLOT, "bmp", out);
		if (exists(out)) return 1;
	}
	if (!Switcher_usesMinarch(entry)) return Switcher_standalonePath(entry, out);

	char path[256];
	strcpy(path, entry->path);
	char m3u_path[256];
	if (!suffixMatch(".m3u", path) && hasM3u(path, m3u_path)) strcpy(path, m3u_path);

	char emu_name[256];
	getEmuName(path, emu_name);
	char* rom_file = strrchr(path, '/') + 1;

	sprintf(out, "%s/.minui/%s/%s.%d.bmp", SHARED_USERDATA_PATH, emu_name, rom_file, AUTO_RESUME_SLOT);
	if (exists(out)) return 1;

	// provisional: captura del último slot manual
	char slot_txt[256];
	sprintf(slot_txt, "%s/.minui/%s/%s.txt", SHARED_USERDATA_PATH, emu_name, rom_file);
	if (exists(slot_txt)) {
		char slot[16];
		getFile(slot_txt, slot, 16);
		sprintf(out, "%s/.minui/%s/%s.%d.bmp", SHARED_USERDATA_PATH, emu_name, rom_file, atoi(slot));
		if (exists(out)) return 1;
	}
	return 0;
}

static int Switcher_slotNum(Entry* entry, int idx) {
	if (idx==SW_AUTO_INDEX) return AUTO_RESUME_SLOT;
	return (Switcher_isNds(entry) || Switcher_isPico(entry) || Switcher_isGbads(entry)) ? idx+1 : idx;
}

static void Switcher_ndsBase(Entry* entry, char* base) {
	char* file = strrchr(entry->path, '/') + 1;
	strcpy(base, file);
	char* dot = strrchr(base, '.');
	if (dot) *dot = '\0';
}

static void Switcher_romFile(Entry* entry, char* emu_name, char* rom_file) {
	char path[256];
	strcpy(path, entry->path);
	char m3u_path[256];
	if (!suffixMatch(".m3u", path) && hasM3u(path, m3u_path)) strcpy(path, m3u_path);
	getEmuName(path, emu_name);
	strcpy(rom_file, strrchr(path, '/') + 1);
}

static int Switcher_slotPath(Entry* entry, int idx, char* out) {
	if (entry->type!=ENTRY_ROM || !prefixMatch(ROMS_PATH, entry->path)) return 0;
	int n = Switcher_slotNum(entry, idx);

	if (Switcher_isNds(entry)) {
		char base[256];
		Switcher_ndsBase(entry, base);
		sprintf(out, "%s/Saves/NDS/Savestates/%s_%d.bmp", SDCARD_PATH, base, n);
		return exists(out);
	}
	if (Switcher_isPico(entry)) {
		Switcher_p8Path(entry, n, "bmp", out);
		return exists(out);
	}
	if (Switcher_isGbads(entry)) {
		Switcher_gbadsPath(entry, n, "bmp", out);
		return exists(out);
	}

	char emu_name[256];
	char rom_file[256];
	Switcher_romFile(entry, emu_name, rom_file);
	sprintf(out, "%s/.minui/%s/%s.%d.bmp", SHARED_USERDATA_PATH, emu_name, rom_file, n);
	return exists(out);
}

static int Switcher_slotExists(Entry* entry, int idx) {
	if (entry->type!=ENTRY_ROM || !prefixMatch(ROMS_PATH, entry->path)) return 0;
	char p[512];
	if (Switcher_isNds(entry)) {
		char base[256];
		Switcher_ndsBase(entry, base);
		sprintf(p, "%s/Saves/NDS/Savestates/%s_%d.dss", SDCARD_PATH, base, Switcher_slotNum(entry, idx));
		return exists(p);
	}
	if (Switcher_isPico(entry)) {
		Switcher_p8Path(entry, Switcher_slotNum(entry, idx), NULL, p);
		return exists(p);
	}
	if (Switcher_isGbads(entry)) {
		Switcher_gbadsPath(entry, Switcher_slotNum(entry, idx), NULL, p);
		return exists(p);
	}
	return Switcher_slotPath(entry, idx, p);
}

static void Switcher_deleteState(Entry* entry, int idx) {
	int n = Switcher_slotNum(entry, idx);
	char p[512];

	if (Switcher_isNds(entry)) {
		char base[256];
		Switcher_ndsBase(entry, base);
		char* ext[2] = { "dss", "bmp" };
		for (int i=0; i<2; i++) {
			sprintf(p, "%s/Saves/NDS/Savestates/%s_%d.%s", SDCARD_PATH, base, n, ext[i]);
			unlink(p);
			sprintf(p, "%s/Emus/%s/%s.pak/savestates/%s_%d.%s", SDCARD_PATH, PLATFORM, SW_TAG_NDS, base, n, ext[i]);
			unlink(p);
		}
		sync();
		return;
	}

	if (Switcher_isGbads(entry)) {
		char* ext[2] = { NULL, "bmp" };
		for (int i=0; i<2; i++) {
			Switcher_gbadsPath(entry, n, ext[i], p);
			unlink(p);
		}
		sync();
		return;
	}

	if (Switcher_isPico(entry)) {
		char* ext[3] = { NULL, "bmp", "loading" };
		for (int i=0; i<3; i++) {
			Switcher_p8Path(entry, n, ext[i], p);
			unlink(p);
		}
		sync();
		return;
	}

	char emu_name[256];
	char rom_file[256];
	Switcher_romFile(entry, emu_name, rom_file);

	sprintf(p, "%s/.minui/%s/%s.%d.bmp", SHARED_USERDATA_PATH, emu_name, rom_file, n);
	unlink(p);
	sprintf(p, "%s/.minui/%s/%s.%d.txt", SHARED_USERDATA_PATH, emu_name, rom_file, n);
	unlink(p);

	char prefix[256];
	sprintf(prefix, "%s-", emu_name);
	DIR* dir = opendir(SHARED_USERDATA_PATH);
	if (dir) {
		struct dirent* entry_dir;
		while ((entry_dir = readdir(dir))!=NULL) {
			if (!prefixMatch(prefix, entry_dir->d_name)) continue;
			sprintf(p, "%s/%s/%s.st%d", SHARED_USERDATA_PATH, entry_dir->d_name, rom_file, n);
			unlink(p);
		}
		closedir(dir);
	}

	char slot_txt[256];
	sprintf(slot_txt, "%s/.minui/%s/%s.txt", SHARED_USERDATA_PATH, emu_name, rom_file);
	if (exists(slot_txt)) {
		char last[16];
		getFile(slot_txt, last, 16);
		if (atoi(last)==n) unlink(slot_txt);
	}
	sync();
}

static void Switcher_startFresh(Entry* entry) {
	if (Switcher_isNds(entry)) {
		putFile("/tmp/nds_fresh", "1");
		Entry_open(entry);
	}
	else if (Switcher_isGbads(entry)) {
		putFile("/tmp/gbads_fresh", "1"); // gba-ds ignores the autosave and starts the game from the beginning
		Entry_open(entry);
	}
	else if (Switcher_isPico(entry)) {
		putFile("/tmp/p8_fresh", "1"); // overlay.so discards the autosave and starts the cart from the beginning
		Entry_open(entry);
	}
	else {
		sw_force_slot = 8;
		Entry_open(entry);
		sw_force_slot = -1;
	}
}

static void Switcher_dim(SDL_Surface* screen, SDL_Rect* box) {
	SDL_Surface* shade = SDL_CreateRGBSurfaceWithFormat(0, box->w, box->h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!shade) return;
	SDL_FillRect(shade, NULL, SDL_MapRGBA(shade->format, 0, 0, 0, 170));
	SDL_SetSurfaceBlendMode(shade, SDL_BLENDMODE_BLEND);
	SDL_Rect dst = *box;
	SDL_BlitSurface(shade, NULL, screen, &dst);
	SDL_FreeSurface(shade);
}

#define MC_LIB_MAX 1024
#define MC_NDS_MAX 4000
#define MC_OPT_PAD 8
#define MC_SCROLL_WIDTH 24
#define MC_SCROLL_HEIGHT 4

typedef struct MCheat {
	char name[128];
	long hoff;
	unsigned int hdr;
	int folder;
	int excl;
	int parent;
	int on;
	int orig;
	int pending;
	int suspect;
	int seen;
	int set;
} MCheat;

typedef struct MZStream {
	const unsigned char* next_in;
	unsigned int avail_in;
	unsigned long total_in;
	unsigned char* next_out;
	unsigned int avail_out;
	unsigned long total_out;
	const char* msg;
	void* state;
	void* zalloc;
	void* zfree;
	void* opaque;
	int data_type;
	unsigned long adler;
	unsigned long reserved;
} MZStream;

static MCheat* mc_list = NULL;
static int mc_n = 0;
static int* mc_vis = NULL;
static int mc_vn = 0;
static int mc_nds = 0;
static char mc_emu[256];
static char mc_core[64];
static char mc_dat[MAX_PATH];
static char mc_state[MAX_PATH];
static char mc_guard[MAX_PATH];
static char mc_warn[MAX_PATH];
static char mc_crash[MAX_PATH];
static char* mc_values[] = { "Disabled", "Enabled", NULL };
static int mc_nsets = 0;
static int mc_cur_set = -1; // -1: todos (NDS o un solo tipo)
static char mc_set_label[CF_MAX_SETS][24];
static char mc_set_file[CF_MAX_SETS][MAX_PATH];

static void Cheats_free(void) {
	free(mc_list);
	mc_list = NULL;
	free(mc_vis);
	mc_vis = NULL;
	mc_n = 0;
	mc_vn = 0;
	mc_nsets = 0;
	mc_cur_set = -1;
}

static void Cheats_decodeEntities(char* s) {
	static const struct { const char* ent; char ch; } map[] = {
		{"&quot;", '"'},
		{"&amp;", '&'},
		{"&apos;", '\''},
		{"&#39;", '\''},
		{"&lt;", '<'},
		{"&gt;", '>'},
		{NULL, 0}
	};
	char* r = s;
	char* w = s;
	while (*r) {
		if (*r=='&') {
			int matched = 0;
			for (int k=0; map[k].ent; k++) {
				size_t n = strlen(map[k].ent);
				if (!strncmp(r, map[k].ent, n)) {
					*w++ = map[k].ch;
					r += n;
					matched = 1;
					break;
				}
			}
			if (matched) continue;
		}
		*w++ = *r++;
	}
	*w = '\0';
}

static int Cheats_coreName(char* emu_name, char* out) {
	out[0] = '\0';
	char pak_path[256];
	sprintf(pak_path, "%s/Emus/%s.pak/launch.sh", PAKS_PATH, emu_name);
	if (!exists(pak_path)) sprintf(pak_path, "%s/Emus/%s/%s.pak/launch.sh", SDCARD_PATH, PLATFORM, emu_name);
	if (exists(pak_path)) {
		char* script = allocFile(pak_path);
		if (script) {
			char* p = strstr(script, "EMU_EXE=");
			if (p) {
				p += 8;
				if (*p=='"' || *p=='\'') p++;
				int n = 0;
				while (*p && *p!='"' && *p!='\'' && *p!='\n' && *p!='\r' && *p!=' ' && n<63) out[n++] = *p++;
				out[n] = '\0';
			}
			free(script);
		}
	}
	if (out[0]) return 1;

	char prefix[256];
	sprintf(prefix, "%s-", emu_name);
	DIR* dir = opendir(USERDATA_PATH);
	if (dir) {
		struct dirent* e;
		while ((e = readdir(dir))!=NULL) {
			if (!prefixMatch(prefix, e->d_name)) continue;
			strncpy(out, e->d_name + strlen(prefix), 63);
			out[63] = '\0';
			break;
		}
		closedir(dir);
	}
	return out[0]!='\0';
}

static int Cheats_setup(Entry* entry) {
	char rom_file[256];
	Switcher_romFile(entry, mc_emu, rom_file);
	char base[512];
	if (mc_nds) {
		char pak[512];
		sprintf(pak, "%s/Emus/%s/%s.pak", SDCARD_PATH, PLATFORM, SW_TAG_NDS);
		sprintf(mc_dat, "%s/usrcheat.dat", pak);
		char dir[512];
		sprintf(dir, "%s/cheats", pak);
		mkdir(dir, 0777);
		char title[256];
		Switcher_ndsBase(entry, title);
		sprintf(base, "%s/%s", dir, title);
	}
	else if (Switcher_isGbads(entry)) {
		// GBADS: los trucos son los de Cheats/GBA y su estado va junto a los estados del juego (lo lee gba-ds al abrir)
		strcpy(mc_core, "GBA");
		char title[256];
		Switcher_ndsBase(entry, title);
		mkdir(GBADS_STATES, 0777);
		sprintf(base, "%s/%s", GBADS_STATES, title);
	}
	else {
		if (!Cheats_coreName(mc_emu, mc_core)) return 0;
		char dir[512];
		sprintf(dir, "%s/%s-%s", USERDATA_PATH, mc_emu, mc_core);
		mkdir(dir, 0777);
		sprintf(base, "%s/%s", dir, rom_file);
	}
	sprintf(mc_state, "%s.cheats", base);
	sprintf(mc_guard, "%s.cheatguard", base);
	sprintf(mc_warn, "%s.cheatwarn", base);
	sprintf(mc_crash, "%s.cheatcrash", base);
	return 1;
}

static void Cheats_parseLibretro(const char* path, int set) {
	FILE* f = fopen(path, "r");
	if (!f) return;
	int off = mc_n;
	char line[512];
	int idx = -1;
	while (fgets(line, sizeof(line), f)) {
		char* n = strchr(line, 13);
		if (n) *n = 0;
		n = strchr(line, 10);
		if (n) *n = 0;
		if (strncmp(line, "cheat", 5)!=0) continue;
		char* eq = strchr(line, 61);
		if (!eq) continue;
		*eq = 0;
		char* prop = line + 5;
		char* val = eq + 1;
		while (*val==' ' || *val=='\t') val++;
		int c_idx = atoi(prop);
		if (c_idx<0 || off + c_idx>=MC_LIB_MAX) continue;
		int real = off + c_idx;

		if (strstr(prop, "_desc")) {
			idx = c_idx;
			if (real>=mc_n) mc_n = real + 1;
			if (*val=='"') {
				val++;
				char* end_q = strrchr(val, '"');
				if (end_q) *end_q = 0;
			}
			Cheats_decodeEntities(val);
			strncpy(mc_list[real].name, val, 127);
			mc_list[real].name[127] = '\0';
			mc_list[real].on = 0;
			mc_list[real].set = set;
		}
		else if (strstr(prop, "_enable") && idx==c_idx) {
			mc_list[real].on = (strcmp(val, "true")==0 || strcmp(val, "1")==0);
		}
	}
	fclose(f);
}

static int Cheats_loadLibretro(Entry* entry) {
	mc_list = calloc(MC_LIB_MAX, sizeof(MCheat));
	if (!mc_list) return 0;
	for (int i=0; i<MC_LIB_MAX; i++) mc_list[i].parent = -1;

	char title[256];
	strcpy(title, strrchr(entry->path, '/') + 1);
	char* dot = strrchr(title, '.');
	if (dot) *dot = '\0';

	// todos los .cht del juego: el normal y los de cada tipo (Action Replay, Game Genie...)
	const char* folders[2] = { mc_emu, mc_core };
	CheatFile files[CF_MAX_SETS];
	int nfiles = CF_gather(title, folders, SDCARD_PATH, files, CF_MAX_SETS);
	mc_nsets = 0;
	for (int i=0; i<nfiles; i++) {
		int s = mc_nsets;
		int before = mc_n;
		Cheats_parseLibretro(files[i].path, s);
		int any = 0;
		for (int j=before; j<mc_n; j++) {
			if (mc_list[j].name[0] && mc_list[j].set==s) { any = 1; break; }
		}
		if (!any) {
			memset(&mc_list[before], 0, sizeof(MCheat) * (size_t)(mc_n - before));
			for (int j=before; j<mc_n; j++) mc_list[j].parent = -1;
			mc_n = before;
			continue;
		}
		snprintf(mc_set_label[s], sizeof(mc_set_label[s]), "%s", files[i].label);
		snprintf(mc_set_file[s], sizeof(mc_set_file[s]), "%s", files[i].path);
		mc_nsets++;
	}
	return mc_nsets>0;
}

static void Cheats_readStateLibretro(void) {
	if (!exists(mc_state)) {
		for (int i=0; i<mc_n; i++) {
			if (mc_list[i].on) mc_list[i].pending = 1;
		}
		return;
	}
	for (int i=0; i<mc_n; i++) mc_list[i].on = 0;
	FILE* f = fopen(mc_state, "r");
	if (!f) return;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char* tab = strrchr(line, '\t');
		if (!tab || strlen(tab + 1)<3) continue;
		*tab = '\0';
		// tipo de truco: "[Tipo] nombre" o, sin prefijo, el normal
		const char* nm = line;
		int want_set = -1;
		if (line[0]=='[') {
			for (int q=0; q<mc_nsets && want_set<0; q++) {
				size_t ll = strlen(mc_set_label[q]);
				if (strcmp(mc_set_label[q], CF_NORMAL) && !strncmp(line + 1, mc_set_label[q], ll) && !strncmp(line + 1 + ll, "] ", 2)) {
					want_set = q;
					nm = line + 1 + ll + 2;
				}
			}
		}
		if (want_set<0) {
			for (int q=0; q<mc_nsets; q++) if (!strcmp(mc_set_label[q], CF_NORMAL)) want_set = q;
		}
		if (want_set<0) continue;
		for (int j=0; j<mc_n; j++) {
			MCheat* c = &mc_list[j];
			if (c->set==want_set && c->name[0] && !c->on && !c->suspect && !strcmp(c->name, nm)) {
				c->on = (tab[1]=='1');
				c->pending = (tab[2]=='1');
				c->suspect = (tab[3]=='1');
				break;
			}
		}
	}
	fclose(f);
}

static unsigned int Cheats_crc32(const unsigned char* p, size_t n) {
	unsigned int c = 0xFFFFFFFFu;
	for (size_t i=0; i<n; i++) {
		c ^= p[i];
		for (int k=0; k<8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
	}
	return ~c;
}

static unsigned int Cheats_rd32(const unsigned char* p) {
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned int)p[3] << 24);
}

static int Cheats_inflate(const unsigned char* in, unsigned int n, unsigned char* out, unsigned int cap) {
	if (!dlopen || !dlsym) return 0;
	void* h = dlopen("libz.so.1", RTLD_NOW);
	if (!h) {
		char p[512];
		sprintf(p, "%s/Emus/%s/%s.pak/libs/libz.so.1", SDCARD_PATH, PLATFORM, SW_TAG_NDS);
		h = dlopen(p, RTLD_NOW);
	}
	if (!h) return 0;
	int (*init2)(MZStream*, int, const char*, int) = (int (*)(MZStream*, int, const char*, int))dlsym(h, "inflateInit2_");
	int (*inf)(MZStream*, int) = (int (*)(MZStream*, int))dlsym(h, "inflate");
	int (*end)(MZStream*) = (int (*)(MZStream*))dlsym(h, "inflateEnd");
	if (!init2 || !inf || !end) return 0;
	MZStream z;
	memset(&z, 0, sizeof(z));
	if (init2(&z, -15, "1.2.11", (int)sizeof(MZStream))!=0) return 0;
	z.next_in = in;
	z.avail_in = n;
	z.next_out = out;
	z.avail_out = cap;
	inf(&z, 2);
	unsigned long total = z.total_out;
	end(&z);
	return total >= 0x160;
}

static int Cheats_romHeader(const char* path, unsigned char* h) {
	FILE* f = fopen(path, "rb");
	if (!f) return 0;
	unsigned char hd[30];
	if (fread(hd, 1, 30, f)!=30) { fclose(f); return 0; }
	if (!memcmp(hd, "PK\3\4", 4)) {
		int method = hd[8] | (hd[9] << 8);
		int nl = hd[26] | (hd[27] << 8);
		int el = hd[28] | (hd[29] << 8);
		fseek(f, 30 + nl + el, SEEK_SET);
		unsigned char* in = malloc(8192);
		if (!in) { fclose(f); return 0; }
		size_t n = fread(in, 1, 8192, f);
		fclose(f);
		int ok = 0;
		memset(h, 0, 0x200);
		if (method==0 && n>=0x200) { memcpy(h, in, 0x200); ok = 1; }
		else if (method==8) ok = Cheats_inflate(in, (unsigned int)n, h, 0x200);
		free(in);
		return ok;
	}
	fseek(f, 0, SEEK_SET);
	memset(h, 0, 0x200);
	size_t n = fread(h, 1, 0x200, f);
	fclose(f);
	return n>=0x160;
}

static long Cheats_findGame(FILE* f, const unsigned char* hdr) {
	unsigned char ix[16];
	long best = -1;
	unsigned int c = Cheats_crc32(hdr, 0x15E);
	for (int i=0; i<100000; i++) {
		fseek(f, 0x100 + 16L * i, SEEK_SET);
		if (fread(ix, 1, 16, f)!=16) break;
		unsigned long long off = 0;
		for (int k=7; k>=0; k--) off = (off << 8) | ix[8 + k];
		if (!off) break;
		if (memcmp(ix, hdr + 0x0C, 4)) continue;
		unsigned int le = ix[4] | (ix[5] << 8) | (ix[6] << 16) | ((unsigned int)ix[7] << 24);
		unsigned int be = ((le & 0xFF) << 24) | ((le & 0xFF00) << 8) | ((le >> 8) & 0xFF00) | (le >> 24);
		if (le==c || be==c || le==~c || be==~c) return (long)off;
		if (best<0) best = (long)off;
	}
	return best;
}

static int Cheats_loadNds(Entry* entry) {
	unsigned char hdr[0x200];
	if (!Cheats_romHeader(entry->path, hdr)) return 0;
	FILE* f = fopen(mc_dat, "rb");
	if (!f) return 0;
	long goff = Cheats_findGame(f, hdr);
	if (goff<0) { fclose(f); return 0; }
	size_t cap = 1 << 20;
	unsigned char* b = malloc(cap);
	if (!b) { fclose(f); return 0; }
	fseek(f, goff, SEEK_SET);
	size_t len = fread(b, 1, cap, f);
	fclose(f);

	size_t p = 0;
	while (p<len && b[p]) p++;
	p = (p + 4) & ~(size_t)3;
	if (p + 36>len) { free(b); return 0; }
	unsigned int cnt = Cheats_rd32(b + p);
	p += 4 + 32;
	if (cnt==0 || cnt>MC_NDS_MAX) { free(b); return 0; }
	mc_list = calloc(cnt, sizeof(MCheat));
	if (!mc_list) { free(b); return 0; }

	int cur_parent = -1;
	unsigned int remaining = 0;
	for (unsigned int i=0; i<cnt; i++) {
		if (p + 8>len) break;
		MCheat* c = &mc_list[mc_n];
		unsigned int h = Cheats_rd32(b + p);
		c->hoff = goff + (long)p;
		c->hdr = h;
		p += 4;
		size_t e = p;
		while (e<len && b[e]) e++;
		size_t e2 = e + 1;
		while (e2<len && b[e2]) e2++;
		if (e2>=len) break;
		size_t nl = e - p;
		if (nl>sizeof(c->name) - 1) nl = sizeof(c->name) - 1;
		memcpy(c->name, b + p, nl);
		c->name[nl] = '\0';
		p = (e2 + 4) & ~(size_t)3;
		c->folder = (h & 0x10000000u)!=0;
		c->excl = c->folder && ((h >> 24) & 1);
		c->on = c->orig = (!c->folder && ((h >> 24) & 1)) ? 1 : 0;
		c->parent = -1;
		if (remaining>0) { c->parent = cur_parent; remaining--; }
		if (c->folder) { cur_parent = mc_n; remaining = h & 0xFFFFFFu; }
		else {
			if (p + 4>len) break;
			p += 4 + 4 * (size_t)Cheats_rd32(b + p);
		}
		mc_n++;
	}
	free(b);
	int real = 0;
	for (int i=0; i<mc_n; i++) if (!mc_list[i].folder && mc_list[i].name[0]) real++;
	return real>0;
}

static void Cheats_readStateNds(void) {
	FILE* f = fopen(mc_state, "r");
	if (f) {
		char line[300];
		while (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\r\n")] = '\0';
			char* tab = strrchr(line, '\t');
			if (!tab || strlen(tab + 1)<3) continue;
			*tab = '\0';
			for (int j=0; j<mc_n; j++) {
				MCheat* c = &mc_list[j];
				if (c->folder || c->seen || strcmp(c->name, line)) continue;
				c->seen = 1;
				int st_on = tab[1]=='1';
				int st_pending = tab[2]=='1';
				c->suspect = tab[3]=='1';
				c->pending = c->on ? (st_on ? st_pending : 1) : 0;
				break;
			}
		}
		fclose(f);
	}
	for (int j=0; j<mc_n; j++) {
		if (!mc_list[j].folder && mc_list[j].on && !mc_list[j].seen) mc_list[j].pending = 1;
	}
}

static void Cheats_saveState(void) {
	FILE* f = fopen(mc_state, "w");
	if (!f) return;
	for (int i=0; i<mc_n; i++) {
		MCheat* c = &mc_list[i];
		if (c->folder || !c->name[0] || !(c->on || c->suspect)) continue;
		// libretro: los de otro tipo llevan "[Tipo] " delante
		if (!mc_nds && mc_nsets>0 && strcmp(mc_set_label[c->set], CF_NORMAL)) fprintf(f, "[%s] %s\t%d%d%d\n", mc_set_label[c->set], c->name, c->on, c->pending, c->suspect);
		else fprintf(f, "%s\t%d%d%d\n", c->name, c->on, c->pending, c->suspect);
	}
	fclose(f);
	sync();
}

static void Cheats_patchDat(void) {
	FILE* f = fopen(mc_dat, "r+b");
	if (!f) return;
	for (int i=0; i<mc_n; i++) {
		MCheat* c = &mc_list[i];
		if (c->folder || c->on==c->orig) continue;
		unsigned int top = (c->hdr >> 24) & 0xFFu;
		top = (top & ~1u) | (unsigned int)c->on;
		fseek(f, c->hoff + 3, SEEK_SET);
		fputc((int)top, f);
	}
	fclose(f);
	sync();
}

static int Cheats_changed(void) {
	for (int i=0; i<mc_n; i++) {
		if (!mc_list[i].folder && mc_list[i].on!=mc_list[i].orig) return 1;
	}
	return 0;
}

static void Cheats_toggle(int i) {
	MCheat* c = &mc_list[i];
	if (c->folder) return;
	int nv = !c->on;
	if (nv && c->parent>=0 && mc_list[c->parent].excl) {
		for (int j=0; j<mc_n; j++) {
			if (mc_list[j].parent==c->parent && mc_list[j].on) {
				mc_list[j].on = 0;
				mc_list[j].pending = 0;
			}
		}
	}
	if (nv && !mc_nds) { // solo un tipo de truco activo a la vez
		for (int j=0; j<mc_n; j++) {
			if (mc_list[j].set!=c->set && mc_list[j].on) {
				mc_list[j].on = 0;
				mc_list[j].pending = 0;
			}
		}
	}
	c->on = nv;
	c->pending = nv ? 1 : 0;
}

// conserva un solo tipo activo (el primero que tenga trucos activos) al leer el estado
static void Cheats_enforceSingle(void) {
	int keep = -1;
	for (int i=0; i<mc_n; i++) {
		if (!mc_list[i].folder && mc_list[i].name[0] && mc_list[i].on) { keep = mc_list[i].set; break; }
	}
	if (keep<0) return;
	for (int i=0; i<mc_n; i++) {
		if (mc_list[i].set!=keep && mc_list[i].on) {
			mc_list[i].on = 0;
			mc_list[i].pending = 0;
		}
	}
}

static int Cheats_group(int j) {
	if (mc_list[j].on) return 0;
	if (mc_list[j].suspect) return 1;
	return 2;
}

static void Cheats_buildVis(void) {
	free(mc_vis);
	mc_vis = malloc(sizeof(int) * (size_t)(mc_n>0 ? mc_n : 1));
	mc_vn = 0;
	if (!mc_vis) return;
	for (int g=0; g<3; g++) {
		for (int j=0; j<mc_n; j++) {
			if (mc_list[j].folder || !mc_list[j].name[0] || Cheats_group(j)!=g) continue;
			if (mc_cur_set>=0 && mc_list[j].set!=mc_cur_set) continue;
			mc_vis[mc_vn++] = j;
		}
	}
}

static void Cheats_label(int real, char* out, int size) {
	MCheat* c = &mc_list[real];
	snprintf(out, size, "%s%s%s", c->on ? "\xE2\x80\xA2 " : "", c->suspect ? "<!> " : "", c->name);
}

static int Mu_hookWake(SDL_Surface* screen, int* dirty);
static void Cheats_message(SDL_Surface* screen, char* msg, char** pairs) {
	int dirty = 1;
	while (1) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_A) || PAD_justPressed(BTN_B)) break;
		PWR_update(&dirty, NULL, NULL, NULL);
		if (Mu_hookWake(screen, &dirty)) continue;
		if (dirty) {
			GFX_clear(screen);
			GFX_blitMessage(font.medium, msg, screen, &(SDL_Rect){0,SCALE1(PADDING),screen->w,screen->h-SCALE1(PILL_SIZE+PADDING)});
			GFX_blitButtonGroup(pairs, 0, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
}

static int Cheats_fit(char* label, int row_w, int value_w, char* out) {
	int pad = SCALE1(MC_OPT_PAD);
	int limit = row_w - value_w - pad - SCALE1(4);
	int min_w = pad*2 + SCALE1(32);
	if (limit<min_w) limit = min_w;
	return GFX_truncateText(font.small, label, out, limit, pad*2);
}

static void Cheats_run(SDL_Surface* screen) {
	int dirty = 1;
	int show_setting = 0;
	int max_visible = (screen->h - ((SCALE1(PADDING + PILL_SIZE) * 2) + SCALE1(BUTTON_SIZE))) / SCALE1(BUTTON_SIZE);
	int count = mc_vn;
	int selected = 0;
	int start = 0;
	int visible_rows = count<max_visible ? count : max_visible;
	int end = visible_rows;

	int value_w = 0;
	for (int k=0; mc_values[k]; k++) {
		int w = 0;
		TTF_SizeUTF8(font.tiny, mc_values[k], &w, NULL);
		if (w>value_w) value_w = w;
	}
	int mw = 0;
	char label[300];
	for (int i=0; i<count; i++) {
		Cheats_label(mc_vis[i], label, sizeof(label));
		int lw = 0;
		TTF_SizeUTF8(font.small, label, &lw, NULL);
		int w = lw + value_w + SCALE1(MC_OPT_PAD*4);
		if (w>mw) mw = w;
	}
	int mw_cap = screen->w - SCALE1(PADDING*2);
	if (mw>mw_cap) mw = mw_cap;

	int running = 1;
	while (running) {
		GFX_startFrame();
		PAD_poll();

		if (PAD_justRepeated(BTN_UP)) {
			selected -= 1;
			if (selected<0) {
				selected = count - 1;
				start = count>max_visible ? count - max_visible : 0;
				end = count;
			}
			else if (selected<start) {
				start -= 1;
				end -= 1;
			}
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_DOWN)) {
			selected += 1;
			if (selected>=count) {
				selected = 0;
				start = 0;
				end = visible_rows;
			}
			else if (selected>=end) {
				start += 1;
				end += 1;
			}
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_L1) || PAD_justRepeated(BTN_R1)) {
			if (count>visible_rows) {
				int old = selected;
				if (PAD_justRepeated(BTN_L1)) {
					selected -= visible_rows;
					start -= visible_rows;
					if (selected<0) selected = 0;
					if (start<0) start = 0;
				}
				else {
					selected += visible_rows;
					start += visible_rows;
					if (selected>count-1) selected = count - 1;
					if (start>count-visible_rows) start = count - visible_rows;
				}
				end = start + visible_rows;
				if (selected!=old) dirty = 1;
			}
		}
		else if (PAD_justRepeated(BTN_LEFT) || PAD_justRepeated(BTN_RIGHT)) {
			Cheats_toggle(mc_vis[selected]);
			dirty = 1;
		}

		if (PAD_justPressed(BTN_B)) running = 0;
		else if (PAD_justPressed(BTN_A)) {
			char full[256];
			snprintf(full, sizeof(full), "%s", mc_list[mc_vis[selected]].name);
			GFX_wrapText(font.medium, full, SCALE1(240), 7);
			Cheats_message(screen, full, (char*[]){ "B","BACK", NULL });
			dirty = 1;
		}

		PWR_update(&dirty, &show_setting, NULL, NULL);
		if (Mu_hookWake(screen, &dirty)) continue;

		if (dirty) {
			GFX_clear(screen);
			GFX_blitHardwareGroup(screen, show_setting);

			char* desc = NULL;
			char desc_buf[256];
			int ox = (screen->w - mw) / 2;
			int oy = SCALE1(PADDING + PILL_SIZE);
			int selected_row = selected - start;
			for (int i=start,j=0; i<end; i++,j++) {
				int real = mc_vis[i];
				SDL_Color text_color = COLOR_WHITE;
				char full_label[300];
				char display_name[300];
				Cheats_label(real, full_label, sizeof(full_label));
				int name_w = Cheats_fit(full_label, mw, value_w, display_name);

				if (j==selected_row) {
					GFX_blitPill(ASSET_OPTION, screen, &(SDL_Rect){ox, oy+SCALE1(j*BUTTON_SIZE), mw, SCALE1(BUTTON_SIZE)});
					GFX_blitPill(ASSET_BUTTON, screen, &(SDL_Rect){ox, oy+SCALE1(j*BUTTON_SIZE), name_w, SCALE1(BUTTON_SIZE)});
					text_color = COLOR_BLACK;
					snprintf(desc_buf, sizeof(desc_buf), "%s", mc_list[real].name);
					GFX_wrapText(font.tiny, desc_buf, SCALE1(240), 3);
					desc = desc_buf;
				}
				SDL_Surface* text = TTF_RenderUTF8_Blended(font.small, display_name, text_color);
				SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox+SCALE1(MC_OPT_PAD), oy+SCALE1((j*BUTTON_SIZE)+1)});
				SDL_FreeSurface(text);

				text = TTF_RenderUTF8_Blended(font.tiny, mc_values[mc_list[real].on ? 1 : 0], COLOR_WHITE);
				SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox + mw - text->w - SCALE1(MC_OPT_PAD), oy+SCALE1((j*BUTTON_SIZE)+3)});
				SDL_FreeSurface(text);
			}

			if (count>max_visible) {
				int sx = (screen->w - SCALE1(MC_SCROLL_WIDTH))/2;
				int sy = SCALE1((PILL_SIZE - MC_SCROLL_HEIGHT) / 2);
				if (start>0) GFX_blitAsset(ASSET_SCROLL_UP, NULL, screen, &(SDL_Rect){sx, SCALE1(PADDING) + sy});
				if (end<count) GFX_blitAsset(ASSET_SCROLL_DOWN, NULL, screen, &(SDL_Rect){sx, screen->h - SCALE1(PADDING + PILL_SIZE + BUTTON_SIZE) + sy});
				char pos_text[32];
				sprintf(pos_text, "%i/%i", selected+1, count);
				SDL_Surface* text = TTF_RenderUTF8_Blended(font.tiny, pos_text, COLOR_WHITE);
				SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
					SCALE1(PADDING + BUTTON_PADDING),
					SCALE1(PADDING) + (SCALE1(PILL_SIZE) - text->h) / 2
				});
				SDL_FreeSurface(text);
			}

			if (desc) {
				int w,h;
				GFX_sizeText(font.tiny, desc, SCALE1(12), &w, &h);
				GFX_blitText(font.tiny, desc, SCALE1(12), COLOR_WHITE, screen, &(SDL_Rect){
					(screen->w - w) / 2,
					screen->h - SCALE1(PADDING) - h,
					w,h
				});
			}

			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
}

static int Cheats_pickSet(SDL_Surface* screen, char** labels, char** descs, int count, int* sel);

// 0 = con trucos activos, 1 = con sospechosos, 2 = el resto
static int Cheats_setGroup(int q) {
	int sus = 0;
	for (int j=0; j<mc_n; j++) {
		if (mc_list[j].set!=q || !mc_list[j].name[0]) continue;
		if (mc_list[j].on) return 0;
		if (mc_list[j].suspect) sus = 1;
	}
	return sus ? 1 : 2;
}

static void Cheats_open(SDL_Surface* screen, Entry* entry) {
	Cheats_free();
	mc_nds = Switcher_isNds(entry);

	int ok = Cheats_setup(entry);
	if (ok) ok = mc_nds ? Cheats_loadNds(entry) : Cheats_loadLibretro(entry);
	if (!ok || mc_n==0) {
		Cheats_free();
		Cheats_message(screen, "No cheats found.", (char*[]){ "B","BACK", NULL });
		return;
	}

	int crashed = exists(mc_guard);
	if (crashed) {
		unlink(mc_guard);
		sync();
	}

	if (mc_nds) Cheats_readStateNds();
	else {
		Cheats_readStateLibretro();
		Cheats_enforceSingle();
		for (int i=0; i<mc_n; i++) mc_list[i].orig = mc_list[i].on;
	}

	int disabled = 0;
	if (crashed) {
		for (int i=0; i<mc_n; i++) {
			MCheat* c = &mc_list[i];
			if (!c->folder && c->on && c->pending) {
				c->on = 0;
				c->pending = 0;
				c->suspect = 1;
				disabled++;
			}
		}
		if (disabled) {
			putFile(mc_warn, "1");
			if (mc_nds) putFile(mc_crash, "1");
		}
	}

	mc_cur_set = -1;
	Cheats_buildVis();
	if (mc_vn==0) {
		Cheats_free();
		Cheats_message(screen, "No cheats found.", (char*[]){ "B","BACK", NULL });
		return;
	}

	if (exists(mc_warn)) {
		unlink(mc_warn);
		Cheats_message(screen, "Cheats were disabled because the\ngame crashed. Suspects are\nmarked with <!>", (char*[]){ "A","OKAY", NULL });
	}

	if (!mc_nds && mc_nsets>1) {
		// varios tipos (Normal, Action Replay, Game Genie...): lista de tipos con • en el que esta en uso
		int map[CF_MAX_SETS];
		static char labels[CF_MAX_SETS][48];
		static char descs[CF_MAX_SETS][MAX_PATH];
		char* lp[CF_MAX_SETS];
		char* dp[CF_MAX_SETS];
		int pos = 0;
		for (int group=0; group<3; group++) {
			int first = pos;
			for (int q=0; q<mc_nsets; q++) if (Cheats_setGroup(q)==group) map[pos++] = q;
			for (int a=first; a<pos; a++) {
				for (int b=a+1; b<pos; b++) {
					if (strcasecmp(mc_set_label[map[b]], mc_set_label[map[a]])<0) {
						int t = map[a];
						map[a] = map[b];
						map[b] = t;
					}
				}
			}
		}
		for (int p=0; p<mc_nsets; p++) {
			const char* path = mc_set_file[map[p]];
			const char* base = strrchr(path, '/');
			snprintf(descs[p], sizeof(descs[p]), "%s", base ? base + 1 : path);
			lp[p] = labels[p];
			dp[p] = descs[p];
		}
		int sel = 0;
		while (1) {
			for (int p=0; p<mc_nsets; p++) {
				int g = Cheats_setGroup(map[p]);
				snprintf(labels[p], sizeof(labels[p]), "%s%s%s", g==0 ? "\xE2\x80\xA2 " : "", g==1 ? "<!> " : "", mc_set_label[map[p]]);
			}
			if (!Cheats_pickSet(screen, lp, dp, mc_nsets, &sel)) break;
			mc_cur_set = map[sel];
			Cheats_buildVis();
			if (mc_vn==0) Cheats_message(screen, "No cheats found.", (char*[]){ "B","BACK", NULL });
			else Cheats_run(screen);
			if (Cheats_changed()) {
				Cheats_saveState();
				for (int i=0; i<mc_n; i++) mc_list[i].orig = mc_list[i].on;
			}
		}
		Cheats_free();
		return;
	}

	Cheats_run(screen);

	if (Cheats_changed()) {
		Cheats_saveState();
		if (mc_nds) Cheats_patchDat();
	}
	Cheats_free();
}

#define OPT_PAD 8
#define OPT_SCROLL_WIDTH 24
#define OPT_SCROLL_HEIGHT 4

typedef struct OptItem {
	char name[160];
	char value[32];
	char desc[200];
	int nopill; // 1: el valor es solo informativo (no es un toggle), sin capsula gris extendida
} OptItem;

typedef struct OptState {
	int selected;
	int start;
} OptState;

enum { OPT_BACK, OPT_CONFIRM, OPT_LEFT, OPT_RIGHT };

#define OPT_LARGE_OFFSET 2
static const char* opt_title = NULL;

// llamada cada cuadro desde Opt_run para refrescar valores en vivo (opcional)
static void (*opt_tick)(OptItem* items, int count, int* dirty) = NULL;

static int Opt_run(SDL_Surface* screen, OptItem* items, int count, OptState* st, int large) {
	int dirty = 1;
	int show_setting = 0;
	int max_visible = large ? MAIN_ROW_COUNT - OPT_LARGE_OFFSET : (screen->h - ((SCALE1(PADDING + PILL_SIZE) * 2) + SCALE1(BUTTON_SIZE))) / SCALE1(BUTTON_SIZE);
	int visible = count<max_visible ? count : max_visible;
	if (st->selected>=count) st->selected = 0;
	if (st->start>count-visible) st->start = count - visible;
	if (st->start<0) st->start = 0;
	if (st->selected<st->start) st->start = st->selected;
	if (st->selected>=st->start+visible) st->start = st->selected - visible + 1;

	int has_values = 0;
	int value_w = 0;
	int widest = 0;
	for (int i=0; i<count; i++) {
		int lw = 0;
		TTF_SizeUTF8(font.small, items[i].name, &lw, NULL);
		if (lw>widest) widest = lw;
		if (items[i].value[0]) {
			has_values = 1;
			int vw = 0;
			TTF_SizeUTF8(font.tiny, items[i].value, &vw, NULL);
			if (vw>value_w) value_w = vw;
		}
	}
	int mw = has_values ? widest + value_w + SCALE1(OPT_PAD*4) : widest + SCALE1(OPT_PAD*2);
	int mw_cap = screen->w - SCALE1(PADDING*2);
	if (mw>mw_cap) mw = mw_cap;

	while (1) {
		GFX_startFrame();
		PAD_poll();
		int result = -1;

		if (PAD_justRepeated(BTN_UP)) {
			st->selected -= 1;
			if (st->selected<0) {
				st->selected = count - 1;
				st->start = count>max_visible ? count - max_visible : 0;
			}
			else if (st->selected<st->start) st->start -= 1;
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_DOWN)) {
			st->selected += 1;
			if (st->selected>=count) {
				st->selected = 0;
				st->start = 0;
			}
			else if (st->selected>=st->start+visible) st->start += 1;
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_L1) || PAD_justRepeated(BTN_R1)) {
			if (count>visible) {
				int old = st->selected;
				if (PAD_justRepeated(BTN_L1)) {
					st->selected -= visible;
					st->start -= visible;
					if (st->selected<0) st->selected = 0;
					if (st->start<0) st->start = 0;
				}
				else {
					st->selected += visible;
					st->start += visible;
					if (st->selected>count-1) st->selected = count - 1;
					if (st->start>count-visible) st->start = count - visible;
				}
				if (st->selected!=old) dirty = 1;
			}
		}
		else if (has_values && PAD_justRepeated(BTN_LEFT)) result = OPT_LEFT;
		else if (has_values && PAD_justRepeated(BTN_RIGHT)) result = OPT_RIGHT;

		if (PAD_justPressed(BTN_B)) result = OPT_BACK;
		else if (PAD_justPressed(BTN_A)) result = OPT_CONFIRM;

		if (opt_tick) opt_tick(items, count, &dirty);
		PWR_update(&dirty, &show_setting, NULL, NULL);
		if (result>=0) return result;

		if (dirty) {
			GFX_clear(screen);
			int hw_w = GFX_blitHardwareGroup(screen, show_setting);

			char* desc = NULL;
			char desc_buf[256];
			int ox = (screen->w - mw) / 2;
			int oy = SCALE1(PADDING + PILL_SIZE);
			int end = st->start + visible;
			int selected_row = st->selected - st->start;
			if (large) {
				if (opt_title) {
					char title_buf[200];
					int title_max = screen->w - SCALE1(PADDING * 2) - hw_w;
					int title_w = GFX_truncateText(font.large, (char*)opt_title, title_buf, title_max, SCALE1(BUTTON_PADDING*2));
					title_w = MIN(title_max, title_w);
					SDL_Surface* title_text = TTF_RenderUTF8_Blended(font.large, title_buf, COLOR_WHITE);
					GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){SCALE1(PADDING), SCALE1(PADDING), title_w, SCALE1(PILL_SIZE)});
					SDL_BlitSurface(title_text, &(SDL_Rect){0, 0, title_w-SCALE1(BUTTON_PADDING*2), title_text->h}, screen, &(SDL_Rect){SCALE1(PADDING+BUTTON_PADDING), SCALE1(PADDING+4)});
					SDL_FreeSurface(title_text);
				}
				for (int i=st->start,j=0; i<end; i++,j++) {
					int y = SCALE1(PADDING + (j+OPT_LARGE_OFFSET)*PILL_SIZE);
					int right = screen->w - SCALE1(PADDING);
					int vw = 0;
					if (items[i].value[0]) TTF_SizeUTF8(font.large, items[i].value, &vw, NULL);
					int avail = right - SCALE1(PADDING) - (vw ? vw + SCALE1(BUTTON_PADDING*2) : 0);
					char display_name[200];
					int tw = GFX_truncateText(font.large, items[i].name, display_name, avail, SCALE1(BUTTON_PADDING*2));
					int pw = avail<tw ? avail : tw;
					SDL_Color color = COLOR_WHITE;
					if (j==selected_row) {
						if (vw && !items[i].nopill) GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){SCALE1(PADDING), y, right - SCALE1(PADDING), SCALE1(PILL_SIZE)});
						GFX_blitPill(ASSET_WHITE_PILL, screen, &(SDL_Rect){SCALE1(PADDING), y, pw, SCALE1(PILL_SIZE)});
						color = COLOR_BLACK;
						if (items[i].desc[0]) {
							snprintf(desc_buf, sizeof(desc_buf), "%s", items[i].desc);
							GFX_wrapText(font.tiny, desc_buf, SCALE1(240), 3);
							desc = desc_buf;
						}
					}
					SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, display_name, color);
					SDL_BlitSurface(text, &(SDL_Rect){0, 0, pw - SCALE1(BUTTON_PADDING*2), text->h}, screen, &(SDL_Rect){SCALE1(PADDING + BUTTON_PADDING), y + SCALE1(4)});
					SDL_FreeSurface(text);
					if (vw) {
						text = TTF_RenderUTF8_Blended(font.large, items[i].value, COLOR_WHITE);
						SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){right - SCALE1(BUTTON_PADDING) - vw, y + SCALE1(4)});
						SDL_FreeSurface(text);
					}
				}
			}
			else for (int i=st->start,j=0; i<end; i++,j++) {
				SDL_Color text_color = COLOR_WHITE;
				char display_name[200];
				int name_w;
				if (has_values) name_w = Cheats_fit(items[i].name, mw, value_w, display_name);
				else {
					snprintf(display_name, sizeof(display_name), "%s", items[i].name);
					int lw = 0;
					TTF_SizeUTF8(font.small, display_name, &lw, NULL);
					name_w = lw + SCALE1(OPT_PAD*2);
				}

				if (j==selected_row) {
					if (items[i].value[0] && !items[i].nopill) GFX_blitPill(ASSET_OPTION, screen, &(SDL_Rect){ox, oy+SCALE1(j*BUTTON_SIZE), mw, SCALE1(BUTTON_SIZE)});
					GFX_blitPill(ASSET_BUTTON, screen, &(SDL_Rect){ox, oy+SCALE1(j*BUTTON_SIZE), name_w, SCALE1(BUTTON_SIZE)});
					text_color = COLOR_BLACK;
					if (items[i].desc[0]) {
						snprintf(desc_buf, sizeof(desc_buf), "%s", items[i].desc);
						GFX_wrapText(font.tiny, desc_buf, SCALE1(240), 3);
						desc = desc_buf;
					}
				}
				SDL_Surface* text = TTF_RenderUTF8_Blended(font.small, display_name, text_color);
				SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox+SCALE1(OPT_PAD), oy+SCALE1((j*BUTTON_SIZE)+1)});
				SDL_FreeSurface(text);

				if (items[i].value[0]) {
					text = TTF_RenderUTF8_Blended(font.tiny, items[i].value, COLOR_WHITE);
					SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox + mw - text->w - SCALE1(OPT_PAD), oy+SCALE1((j*BUTTON_SIZE)+3)});
					SDL_FreeSurface(text);
				}
			}

			if (large && count>max_visible) {
				int sx = (screen->w - SCALE1(OPT_SCROLL_WIDTH))/2;
				if (st->start>0) GFX_blitAsset(ASSET_SCROLL_UP, NULL, screen, &(SDL_Rect){sx, SCALE1(PADDING + PILL_SIZE + (PILL_SIZE - OPT_SCROLL_HEIGHT) / 2)});
				if (end<count) GFX_blitAsset(ASSET_SCROLL_DOWN, NULL, screen, &(SDL_Rect){sx, SCALE1(PADDING + (visible+OPT_LARGE_OFFSET)*PILL_SIZE + 4)});
			}
			if (!large && count>max_visible) {
				int sx = (screen->w - SCALE1(OPT_SCROLL_WIDTH))/2;
				int sy = SCALE1((PILL_SIZE - OPT_SCROLL_HEIGHT) / 2);
				if (st->start>0) GFX_blitAsset(ASSET_SCROLL_UP, NULL, screen, &(SDL_Rect){sx, SCALE1(PADDING) + sy});
				if (end<count) GFX_blitAsset(ASSET_SCROLL_DOWN, NULL, screen, &(SDL_Rect){sx, screen->h - SCALE1(PADDING + PILL_SIZE + BUTTON_SIZE) + sy});
				char pos_text[32];
				sprintf(pos_text, "%i/%i", st->selected+1, count);
				SDL_Surface* text = TTF_RenderUTF8_Blended(font.tiny, pos_text, COLOR_WHITE);
				SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
					SCALE1(PADDING + BUTTON_PADDING),
					SCALE1(PADDING) + (SCALE1(PILL_SIZE) - text->h) / 2
				});
				SDL_FreeSurface(text);
			}

			if (desc) {
				int w,h;
				GFX_sizeText(font.tiny, desc, SCALE1(12), &w, &h);
				GFX_blitText(font.tiny, desc, SCALE1(12), COLOR_WHITE, screen, &(SDL_Rect){
					(screen->w - w) / 2,
					screen->h - SCALE1(large ? 3 : PADDING) - h, // en la lista grande baja para no pisar la flecha de scroll inferior
					w,h
				});
			}

			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
}

// lista de tipos de truco (Game Switcher): devuelve 1 si se eligio uno (en *sel), 0 si se salio
static int Cheats_pickSet(SDL_Surface* screen, char** labels, char** descs, int count, int* sel) {
	OptItem items[CF_MAX_SETS];
	static OptState st;
	memset(items, 0, sizeof(items));
	for (int i=0; i<count; i++) {
		snprintf(items[i].name, sizeof(items[i].name), "%s", labels[i]);
		snprintf(items[i].desc, sizeof(items[i].desc), "%s", descs[i]);
		items[i].nopill = 1;
	}
	opt_title = "Cheats";
	int ev = Opt_run(screen, items, count, &st, 0);
	opt_title = NULL;
	if (ev!=OPT_CONFIRM) { st.selected = 0; st.start = 0; return 0; }
	*sel = st.selected;
	return 1;
}

static int Wifi_isUp(void) {
	char status[16] = {0};
	getFile("/sys/class/net/wlan0/operstate", status, 16);
	return prefixMatch("up", status);
}

static int Wifi_isEnabled(void) {
	if (Wifi_isUp()) return 1;
	int enabled = 0;
	FILE* p = popen("/bin/bash -c '. /etc/profile; get_setting wifi.enabled' 2>/dev/null", "r");
	if (p) {
		char line[32] = {0};
		if (fgets(line, sizeof(line), p)) enabled = atoi(line)==1;
		pclose(p);
	}
	return enabled;
}

static void Wifi_currentName(char* out, int cap) {
	out[0] = '\0';
	FILE* p = popen("iw dev wlan0 link 2>/dev/null", "r");
	if (!p) return;
	char line[256];
	while (fgets(line, sizeof(line), p)) {
		char* s = strstr(line, "SSID: ");
		if (s) {
			s += 6;
			s[strcspn(s, "\r\n")] = '\0';
			snprintf(out, cap, "%s", s);
			break;
		}
	}
	pclose(p);
}

static void Sys_quote(const char* in, char* out, size_t cap) {
	size_t o = 0;
	out[o++] = '\'';
	for (; *in && o+6<cap; in++) {
		if (*in=='\'') {
			memcpy(out + o, "'\\''", 4);
			o += 4;
		}
		else out[o++] = *in;
	}
	out[o++] = '\'';
	out[o] = '\0';
}

static int Sys_busy(SDL_Surface* screen, char* msg, char* cmd, int wait_up) {
	char full[2048];
	snprintf(full, sizeof(full), ". /etc/profile; { %s; } >/dev/null 2>&1", cmd);
	pid_t pid = fork();
	if (pid==0) {
		execl("/bin/bash", "bash", "-c", full, (char*)NULL);
		execl("/bin/sh", "sh", "-c", full, (char*)NULL);
		_exit(127);
	}

	int dirty = 1;
	int done = pid<0;
	uint32_t min_at = 0;
	uint32_t end_at = 0;
	if (done) {
		min_at = SDL_GetTicks();
		end_at = min_at + wait_up*1000;
	}
	while (1) {
		GFX_startFrame();
		PAD_poll();
		if (!done) {
			int status;
			if (waitpid(pid, &status, WNOHANG)==pid) {
				done = 1;
				min_at = SDL_GetTicks() + 1500;
				end_at = SDL_GetTicks() + wait_up*1000;
			}
		}
		else {
			uint32_t now = SDL_GetTicks();
			if (!wait_up) break;
			if (now>=min_at && Wifi_isUp()) break;
			if (now>=end_at) break;
		}
		PWR_update(&dirty, NULL, NULL, NULL);
		if (dirty) {
			GFX_clear(screen);
			GFX_blitMessage(font.large, msg, screen, &(SDL_Rect){0,0,screen->w,screen->h});
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	return Wifi_isUp();
}

// ---------------------------------------------------------------------------
// Smart Wi-Fi: el Wi-Fi se enciende solo cuando alguien lo necesita y se apaga al terminar.
// smartwifi.sh lleva las "reservas" y un vigilante que lo apaga cuando ya nadie lo usa.
// ---------------------------------------------------------------------------
#define NET_HOSTNAME "maxui"
#define SMART_FLAG SHARED_USERDATA_PATH "/smart_wifi"
#define SMART_BIN SYSTEM_PATH "/bin/smartwifi.sh"

static int Smart_on(void) { return exists(SMART_FLAG); }

// ejecuta smartwifi.sh <verbo> <nombre> <pid de MinUI> [segundos]; espera y devuelve su codigo de salida
static int Smart_call(const char* verb, const char* name, const char* arg) {
	char pidstr[16];
	snprintf(pidstr, sizeof(pidstr), "%d", (int)getpid());
	pid_t pid = fork();
	if (pid==0) {
		int fd = open("/dev/null", O_RDWR);
		if (fd>=0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd>2) close(fd); }
		if (arg) execlp("sh", "sh", SMART_BIN, verb, name, pidstr, arg, (char*)NULL);
		else execlp("sh", "sh", SMART_BIN, verb, name, pidstr, (char*)NULL);
		_exit(127);
	}
	if (pid<0) return -1;
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// enciende el Wi-Fi (si hace falta) mostrando "Connecting..."; B cancela. Devuelve 1 si hay red.
static int smart_cancelled = 0;
static int Smart_up(SDL_Surface* screen, const char* name, int radio_only) {
	smart_cancelled = 0;
	if (Wifi_isUp()) { Smart_call("lease", name, NULL); return 1; }
	char pidstr[16];
	snprintf(pidstr, sizeof(pidstr), "%d", (int)getpid());
	pid_t pid = fork();
	if (pid==0) {
		int fd = open("/dev/null", O_RDWR);
		if (fd>=0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd>2) close(fd); }
		if (radio_only) execlp("sh", "sh", SMART_BIN, "up", name, pidstr, "20", "--radio", (char*)NULL);
		else execlp("sh", "sh", SMART_BIN, "up", name, pidstr, "20", (char*)NULL);
		_exit(127);
	}
	if (pid<0) return 0;
	int dirty = 1, done = 0, rc = -1;
	unsigned long t0 = SDL_GetTicks();
	while (!quit && !done) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_B)) { smart_cancelled = 1; break; }
		int st = 0;
		if (waitpid(pid, &st, WNOHANG)==pid) { done = 1; rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1; break; }
		if (SDL_GetTicks()-t0 > 30000) break;
		PWR_update(&dirty, NULL, NULL, NULL);
		if (dirty) {
			GFX_clear(screen);
			GFX_blitMessage(font.large, "Connecting to Wi-Fi...", screen, &(SDL_Rect){0,0,screen->w,screen->h});
			GFX_blitButtonGroup((char*[]){ "B","CANCEL", NULL }, 0, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	if (!done) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }
	if (rc!=0) { Smart_call("down", name, NULL); return 0; }
	return 1;
}

// red para una accion del usuario: si no hay Wi-Fi y Smart Wi-Fi esta activo, se conecta; si no, avisa con offmsg
static int Smart_acquire(SDL_Surface* screen, const char* name, char* offmsg) {
	if (Wifi_isUp()) { if (Smart_on()) Smart_call("lease", name, NULL); return 1; }
	if (Smart_on()) {
		if (Smart_up(screen, name, 0)) return 1;
		if (!smart_cancelled) Cheats_message(screen, "Could not connect\nto Wi-Fi. Check your\nsaved network.", (char*[]){ "A","OKAY", NULL });
		return 0;
	}
	Cheats_message(screen, offmsg, (char*[]){ "A","OKAY", NULL });
	return 0;
}
static void Smart_release(const char* name) { if (Smart_on()) Smart_call("down", name, NULL); }

#define WIFI_MAX 64

typedef struct WifiNet {
	char name[96];
	char service[200];
	int open;
	int connected;
} WifiNet;

static int Wifi_list(WifiNet* nets, int max) {
	int n = 0;
	FILE* p = popen("connmanctl services 2>/dev/null", "r");
	if (!p) return 0;
	char line[512];
	while (n<max && fgets(line, sizeof(line), p)) {
		line[strcspn(line, "\r\n")] = '\0';
		char* last = NULL;
		for (char* q = line; (q = strstr(q, " wifi_")); q++) last = q;
		if (!last || last - line<4) continue;

		char* service = last + 1;
		if (strstr(service, "_ieee8021x")) continue;

		char name[96];
		int len = (int)(last - line) - 4;
		if (len>(int)sizeof(name) - 1) len = sizeof(name) - 1;
		memcpy(name, line + 4, len);
		name[len] = '\0';
		while (len>0 && name[len-1]==' ') name[--len] = '\0';
		char* start = name;
		while (*start==' ') start++;
		if (!*start) continue;

		int dup = 0;
		for (int i=0; i<n; i++) {
			if (!strcmp(nets[i].name, start)) { dup = 1; break; }
		}
		if (dup) continue;

		WifiNet* net = &nets[n++];
		snprintf(net->name, sizeof(net->name), "%s", start);
		snprintf(net->service, sizeof(net->service), "%s", service);
		net->open = strstr(service, "_none")!=NULL;
		net->connected = memchr(line, 'O', 3)!=NULL || memchr(line, 'R', 3)!=NULL;
	}
	pclose(p);
	return n;
}

static const char* kb_lo[4] = { "`1234567890-=", "qwertyuiop[]\\", "asdfghjkl;'", "zxcvbnm,./" };
static const char* kb_hi[4] = { "~!@#$%^&*()_+", "QWERTYUIOP{}|", "ASDFGHJKL:\"", "ZXCVBNM<>?" };
static const char* kb_special[3] = { "shift", "space", "enter" };

typedef struct KbLayout {
	int sw;
	int key;
	int kh;
	int gap;
	int left;
	int top;
	int wide;
} KbLayout;

static int Kb_count(int row) {
	return row<4 ? (int)strlen(kb_lo[row]) : 3;
}

static SDL_Rect Kb_rect(KbLayout* L, int row, int col) {
	SDL_Rect r;
	int pitch = L->key + L->gap;
	r.y = L->top + row * (L->kh + L->gap);
	r.h = L->kh;
	if (row<4) {
		int off = row==2 ? pitch : (row==3 ? pitch * 3 / 2 : 0);
		r.x = L->left + off + col * pitch;
		r.w = L->key;
	}
	else {
		int total = 3 * L->wide + 2 * L->gap;
		r.x = (L->sw - total) / 2 + col * (L->wide + L->gap);
		r.w = L->wide;
	}
	return r;
}

static void Kb_blitText(SDL_Surface* screen, TTF_Font* f, const char* s, SDL_Color color, SDL_Rect* r) {
	SDL_Surface* text = TTF_RenderUTF8_Blended(f, s, color);
	if (!text) return;
	SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){r->x + (r->w - text->w) / 2, r->y + (r->h - text->h) / 2});
	SDL_FreeSurface(text);
}

static int Kb_run(SDL_Surface* screen, char* title, char* buf, int cap) {
	buf[0] = '\0';
	int len = 0;
	int row = 2;
	int col = 3;
	int shift = 0;
	int dirty = 1;
	int show_setting = 0;

	KbLayout L;
	L.sw = screen->w;
	int margin = SCALE1(16);
	L.gap = SCALE1(2);
	L.key = (screen->w - margin*2 - L.gap*12) / 13;
	L.kh = L.key + SCALE1(6);
	L.left = (screen->w - (L.key*13 + L.gap*12)) / 2;
	L.wide = L.key * 9 / 4;
	int title_y = SCALE1(14);
	int input_y = SCALE1(62);
	int input_h = L.kh + SCALE1(8);
	L.top = input_y + input_h + SCALE1(14);

	Uint32 c_key = SDL_MapRGB(screen->format, 0x26, 0x28, 0x26);
	Uint32 c_sel = SDL_MapRGB(screen->format, 0xFF, 0xFF, 0xFF);
	Uint32 c_on = SDL_MapRGB(screen->format, 0x66, 0x68, 0x66);

	while (1) {
		GFX_startFrame();
		PAD_poll();

		if (PAD_justRepeated(BTN_LEFT)) {
			int n = Kb_count(row);
			col = (col + n - 1) % n;
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_RIGHT)) {
			col = (col + 1) % Kb_count(row);
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_UP) || PAD_justRepeated(BTN_DOWN)) {
			SDL_Rect cur = Kb_rect(&L, row, col);
			int cx = cur.x + cur.w / 2;
			row = (row + (PAD_justRepeated(BTN_DOWN) ? 1 : 4)) % 5;
			int best = 0;
			int best_d = 1 << 30;
			for (int c=0; c<Kb_count(row); c++) {
				SDL_Rect r = Kb_rect(&L, row, c);
				int d = abs(r.x + r.w / 2 - cx);
				if (d<best_d) { best_d = d; best = c; }
			}
			col = best;
			dirty = 1;
		}

		if (PAD_justPressed(BTN_Y)) return 0;
		else if (PAD_justPressed(BTN_X)) return 1;
		else if (PAD_justPressed(BTN_B)) {
			if (len>0) buf[--len] = '\0';
			dirty = 1;
		}
		else if (PAD_justPressed(BTN_A)) {
			if (row<4) {
				if (len<cap-1) {
					buf[len++] = (shift ? kb_hi : kb_lo)[row][col];
					buf[len] = '\0';
				}
			}
			else if (col==0) shift = !shift;
			else if (col==1) {
				if (len<cap-1) {
					buf[len++] = ' ';
					buf[len] = '\0';
				}
			}
			else return 1;
			dirty = 1;
		}

		PWR_update(&dirty, &show_setting, NULL, NULL);

		if (dirty) {
			GFX_clear(screen);

			char shown[200];
			GFX_truncateText(font.large, title, shown, screen->w - margin*2, 0);
			SDL_Rect tr = {0, title_y, screen->w, SCALE1(PILL_SIZE)};
			Kb_blitText(screen, font.large, shown, COLOR_WHITE, &tr);

			SDL_Rect box = {L.left, input_y, L.key*13 + L.gap*12, input_h};
			SDL_FillRect(screen, &box, c_key);
			char* text = buf;
			char tail[200];
			int tw = 0;
			TTF_SizeUTF8(font.large, text, &tw, NULL);
			if (tw>box.w - SCALE1(16)) {
				int skip = 0;
				while (buf[skip]) {
					snprintf(tail, sizeof(tail), "...%s", buf + skip);
					TTF_SizeUTF8(font.large, tail, &tw, NULL);
					if (tw<=box.w - SCALE1(16)) break;
					skip++;
				}
				text = tail;
			}
			if (text[0]) Kb_blitText(screen, font.large, text, COLOR_WHITE, &box);

			for (int r=0; r<5; r++) {
				for (int c=0; c<Kb_count(r); c++) {
					SDL_Rect kr = Kb_rect(&L, r, c);
					int selected = r==row && c==col;
					Uint32 fill = selected ? c_sel : ((r==4 && c==0 && shift) ? c_on : c_key);
					SDL_FillRect(screen, &kr, fill);
					char one[2] = {0, 0};
					const char* label;
					if (r<4) {
						one[0] = (shift ? kb_hi : kb_lo)[r][c];
						label = one;
					}
					else label = kb_special[c];
					Kb_blitText(screen, font.medium, label, selected ? COLOR_BLACK : COLOR_WHITE, &kr);
				}
			}

			if (show_setting && !GetHDMI()) GFX_blitHardwareHints(screen, show_setting);
			else GFX_blitButtonGroup((char*[]){ "B","DELETE", NULL }, 0, screen, 0);
			GFX_blitButtonGroup((char*[]){ "Y","EXIT", "X","ENTER", NULL }, 0, screen, 1);

			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
}

static void Wifi_connect(SDL_Surface* screen, WifiNet* net, char* psk) {
	char ssid_q[400];
	char psk_q[400];
	Sys_quote(net->name, ssid_q, sizeof(ssid_q));
	char cmd[1400];
	if (net->open) {
		snprintf(cmd, sizeof(cmd), "hostname " NET_HOSTNAME "; set_setting system.hostname " NET_HOSTNAME "; set_setting wifi.ssid %s; set_setting wifi.key default; wifictl enable %s", ssid_q, ssid_q);
	}
	else {
		Sys_quote(psk, psk_q, sizeof(psk_q));
		snprintf(cmd, sizeof(cmd), "hostname " NET_HOSTNAME "; set_setting system.hostname " NET_HOSTNAME "; set_setting wifi.ssid %s; set_setting wifi.key %s; wifictl enable %s %s", ssid_q, psk_q, ssid_q, psk_q);
	}
	int up = Sys_busy(screen, "Connecting...", cmd, 25);
	if (up) {
		char msg[200];
		snprintf(msg, sizeof(msg), "Connected to\n%s", net->name);
		GFX_wrapText(font.medium, msg, SCALE1(240), 4);
		Cheats_message(screen, msg, (char*[]){ "A","OKAY", NULL });
	}
	else Cheats_message(screen, "Could not connect.\nCheck the password.", (char*[]){ "A","OKAY", NULL });
}

static void Wifi_scanMenu(SDL_Surface* screen) {
	if (Smart_on()) {
		if (!Wifi_isUp() && !Smart_up(screen, "menu", 1)) {
			if (!smart_cancelled) Cheats_message(screen, "Could not turn\nWi-Fi on.", (char*[]){ "B","BACK", NULL });
			return;
		}
	}
	else if (!Wifi_isEnabled()) {
		Cheats_message(screen, "Turn Wi-Fi on\nto scan for networks.", (char*[]){ "B","BACK", NULL });
		return;
	}
	Sys_busy(screen, "Scanning...", "connmanctl scan wifi", 0);

	WifiNet nets[WIFI_MAX];
	int n = Wifi_list(nets, WIFI_MAX);
	if (n==0) {
		Cheats_message(screen, "No networks found.", (char*[]){ "B","BACK", NULL });
		return;
	}

	OptItem items[WIFI_MAX];
	for (int i=0; i<n; i++) {
		memset(&items[i], 0, sizeof(OptItem));
		snprintf(items[i].name, sizeof(items[i].name), "%s", nets[i].name);
		snprintf(items[i].value, sizeof(items[i].value), "%s", nets[i].connected ? "Connected" : (nets[i].open ? "Open" : "Secured"));
		items[i].nopill = 1;
	}

	OptState st = {0, 0};
	while (1) {
		int ev = Opt_run(screen, items, n, &st, 0);
		if (ev==OPT_BACK) return;
		if (ev!=OPT_CONFIRM) continue;

		WifiNet* net = &nets[st.selected];
		char psk[80] = {0};
		if (!net->open) {
			char title[200];
			snprintf(title, sizeof(title), "Password: %s", net->name);
			if (!Kb_run(screen, title, psk, 64)) continue;
			if (strlen(psk)<8) {
				Cheats_message(screen, "Password must be\n8 to 63 characters.", (char*[]){ "A","OKAY", NULL });
				continue;
			}
		}
		Wifi_connect(screen, net, psk);
		return;
	}
}

// definidos mas abajo (usan Sys_popen)
static int Ssh_isOn(void);
static void Ssh_set(SDL_Surface* screen, int on);
static int Http_isOn(void);
static void Http_set(SDL_Surface* screen, int on);
static void Net_showInfo(SDL_Surface* screen, int http);
static void Net_ip(char* out, int cap);
static int Net_ctl(SDL_Surface* screen, char* label, char* args);
static void Net_poll(int* dirty, int force);
static int Pid_alive(const char* file, const char* comm);

// 0 = Smart Wi-Fi, 1 = Enable, 2 = Disable
static int Wifi_mode(void) {
	if (Smart_on()) return 0;
	return Wifi_isEnabled() ? 1 : 2;
}

static void Wifi_setMode(SDL_Surface* screen, int mode) {
	int cur = Wifi_mode();
	if (mode==cur) return;
	if (mode==0) {
		putFile(SMART_FLAG, "1");
		unlink(WIFI_FLAG_PATH);
		system("/bin/bash -c '. /etc/profile; set_setting wifi.enabled 0' >/dev/null 2>&1");
		Smart_call("lease", "menu", NULL); // tambien arranca el vigilante; sin red activa lo apaga al salir del menu
		return;
	}
	if (cur==0) {
		unlink(SMART_FLAG);
		Smart_call("stop", "menu", NULL);
	}
	if (mode==1) {
		putFile(WIFI_FLAG_PATH, "1");
		Sys_busy(screen, "Enabling Wi-Fi...", "set_setting wifi.enabled 1; wifictl enable", 20);
	}
	else {
		unlink(WIFI_FLAG_PATH);
		Sys_busy(screen, "Disabling Wi-Fi...", "sh " SYSTEM_PATH "/bin/netctl.sh ssh-stop; sh " SYSTEM_PATH "/bin/netctl.sh http-stop; wifictl disable; set_setting wifi.enabled 0", 0);
	}
}

static void Wifi_menu(SDL_Surface* screen) {
	OptState st = {0, 0};
	if (Smart_on()) Smart_call("lease", "menu", NULL); // mientras el menu esta abierto el Wi-Fi no se apaga solo
	while (1) {
		Net_poll(NULL, 1);
		int mode = Wifi_mode();
		char current[96];
		Wifi_currentName(current, sizeof(current));
		int ssh = Ssh_isOn();
		int http = Http_isOn();
		char ip[40];
		Net_ip(ip, sizeof(ip));

		OptItem items[4];
		memset(items, 0, sizeof(items));
		snprintf(items[0].name, sizeof(items[0].name), "Wi-Fi");
		snprintf(items[0].value, sizeof(items[0].value), "%s", mode==0 ? "Smart Wi-Fi" : (mode==1 ? "Enable" : "Disable"));
		if (mode==0) snprintf(items[0].desc, sizeof(items[0].desc), "Smart Wi-Fi: turns on by itself only when needed, then off. Saves battery.");
		else if (mode==1) snprintf(items[0].desc, sizeof(items[0].desc), "Enable: always on, uses more battery.%s%s", current[0] ? " Connected: " : "", current);
		else snprintf(items[0].desc, sizeof(items[0].desc), "Disable: always off. Best battery life, no online features.");
		snprintf(items[1].name, sizeof(items[1].name), "Scan");
		snprintf(items[1].desc, sizeof(items[1].desc), "Search for nearby networks");
		snprintf(items[2].name, sizeof(items[2].name), "SSH");
		snprintf(items[2].value, sizeof(items[2].value), "%s", ssh ? "Enabled" : "Disabled");
		if (ssh) snprintf(items[2].desc, sizeof(items[2].desc), "ssh root@maxui - press A for details");
		else snprintf(items[2].desc, sizeof(items[2].desc), "Remote terminal access. Press A to turn on.");
		snprintf(items[3].name, sizeof(items[3].name), "File Transfer");
		snprintf(items[3].value, sizeof(items[3].value), "%s", http ? "Enabled" : "Disabled");
		if (http) snprintf(items[3].desc, sizeof(items[3].desc), "http://maxui:8080 - press A for details");
		else snprintf(items[3].desc, sizeof(items[3].desc), "Manage your games and saves from a web browser. Press A to turn on.");

		int ev = Opt_run(screen, items, 4, &st, 1);
		if (ev==OPT_BACK) { Smart_release("menu"); return; }
		if (st.selected==0) {
			int next = (ev==OPT_LEFT) ? (mode+2)%3 : (mode+1)%3;
			Wifi_setMode(screen, next);
		}
		else if (st.selected==1) {
			if (ev==OPT_CONFIRM) Wifi_scanMenu(screen);
		}
		else if (st.selected==2 || st.selected==3) {
			int is_http = st.selected==3;
			int on = is_http ? http : ssh;
			if (ev==OPT_CONFIRM && on) {
				if (!is_http) Net_ctl(screen, "Checking SSH...", "ssh-ensure");
				Net_showInfo(screen, is_http);
			}
			else if (on) {
				if (is_http) Http_set(screen, 0); else Ssh_set(screen, 0);
			}
			else {
				if (!Wifi_isUp()) {
					if (!(Smart_on() && Smart_up(screen, "menu", 0))) {
						if (!(Smart_on() && smart_cancelled))
							Cheats_message(screen, Smart_on() ? "Could not connect\nto Wi-Fi. Check your\nsaved network." : "Connect to Wi-Fi first.", (char*[]){ "A","OKAY", NULL });
						continue;
					}
				}
				if (is_http) Http_set(screen, 1); else Ssh_set(screen, 1);
				if (ev==OPT_CONFIRM && (is_http ? Http_isOn() : Ssh_isOn())) Net_showInfo(screen, is_http);
			}
		}
	}
}

static int Ra_confirm(SDL_Surface* screen, char* msg, char* yes_label);

#define BT_MAX 48

typedef struct BtDev {
	char mac[20];
	char name[96];
	int paired;
	int connected;
	int seen;
} BtDev;

static FILE* Sys_popen(const char* cmd) {
	char full[2048];
	snprintf(full, sizeof(full), ". /etc/profile; %s", cmd);
	char quoted[4200];
	Sys_quote(full, quoted, sizeof(quoted));
	char line[4400];
	snprintf(line, sizeof(line), "/bin/bash -c %s 2>/dev/null", quoted);
	return popen(line, "r");
}

#define NETCTL_BIN SYSTEM_PATH "/bin/netctl.sh"
#define NETCTL_MSG "/tmp/netctl.msg"

// ejecuta netctl.sh con una accion; devuelve 1 si termino bien.
// si falla, muestra el motivo que dejo el script en NETCTL_MSG
static int Net_ctl(SDL_Surface* screen, char* label, char* args) {
	if (!exists(NETCTL_BIN)) {
		Cheats_message(screen, "netctl.sh is missing\nfrom the system bin folder.", (char*[]){ "A","OKAY", NULL });
		return 0;
	}
	unlink(NETCTL_MSG);
	char cmd[512];
	snprintf(cmd, sizeof(cmd), "sh " NETCTL_BIN " %s", args);
	Sys_busy(screen, label, cmd, 0);

	char text[400] = {0};
	int ok = 0;
	FILE* f = fopen(NETCTL_MSG, "r");
	if (f) {
		char first[64] = {0};
		if (fgets(first, sizeof(first), f)) {
			ok = strncmp(first, "OK", 2)==0;
			size_t n = fread(text, 1, sizeof(text)-1, f);
			text[n] = '\0';
		}
		fclose(f);
	}
	if (!ok) {
		if (!text[0]) snprintf(text, sizeof(text), "Something went wrong.");
		Cheats_message(screen, text, (char*[]){ "A","OKAY", NULL });
	}
	return ok;
}

static int Bt_isOn(void) {
	int on = 0;
	FILE* p = Sys_popen("systemctl is-active bluetooth >/dev/null 2>&1 && bluetoothctl show | grep -q 'Powered: yes' && echo 1");
	if (p) {
		char line[16] = {0};
		if (fgets(line, sizeof(line), p)) on = atoi(line)==1;
		pclose(p);
	}
	return on;
}

static void Bt_status(BtDev* dev) {
	dev->paired = 0;
	dev->connected = 0;
	dev->seen = 0;
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "bluetoothctl info %s", dev->mac);
	FILE* p = Sys_popen(cmd);
	if (!p) return;
	char line[256];
	while (fgets(line, sizeof(line), p)) {
		if (strstr(line, "Paired: yes")) dev->paired = 1;
		if (strstr(line, "Connected: yes")) dev->connected = 1;
		if (strstr(line, "RSSI:")) dev->seen = 1;
	}
	pclose(p);
	if (dev->connected) dev->seen = 1;
}

static int Bt_validMac(const char* s) {
	if (strlen(s)<17) return 0;
	for (int i=0; i<17; i++) {
		if ((i%3)==2) { if (s[i]!=':') return 0; }
		else if (!isxdigit((unsigned char)s[i])) return 0;
	}
	return 1;
}

static int Bt_list(BtDev* devs, int max) {
	int n = 0;
	FILE* p = Sys_popen("bluetoothctl devices");
	if (!p) return 0;
	char line[512];
	while (n<max && fgets(line, sizeof(line), p)) {
		line[strcspn(line, "\r\n")] = '\0';
		char* s = strstr(line, "Device ");
		if (!s) continue;
		s += 7;
		if (!Bt_validMac(s) || s[17]!=' ') continue;
		char* name = s + 18;
		while (*name==' ') name++;
		if (!*name) continue;
		if (strlen(name)==17 && name[2]=='-' && name[5]=='-') continue;

		int dup = 0;
		for (int i=0; i<n; i++) {
			if (!strncmp(devs[i].mac, s, 17)) { dup = 1; break; }
		}
		if (dup) continue;

		BtDev* dev = &devs[n++];
		memcpy(dev->mac, s, 17);
		dev->mac[17] = '\0';
		snprintf(dev->name, sizeof(dev->name), "%s", name);
	}
	pclose(p);
	for (int i=0; i<n; i++) Bt_status(&devs[i]);
	return n;
}

static void Bt_connect(SDL_Surface* screen, BtDev* dev, int scanned) {
	char args[96];
	snprintf(args, sizeof(args), "bt-connect %s %s", dev->mac, scanned ? "scan" : "known");
	if (Net_ctl(screen, "Connecting...", args)) {
		char msg[200];
		snprintf(msg, sizeof(msg), "Connected to\n%s", dev->name);
		GFX_wrapText(font.medium, msg, SCALE1(240), 4);
		Cheats_message(screen, msg, (char*[]){ "A","OKAY", NULL });
	}
}

static void Bt_scanMenu(SDL_Surface* screen) {
	if (!Bt_isOn()) {
		Cheats_message(screen, "Turn Bluetooth on\nto scan for devices.", (char*[]){ "B","BACK", NULL });
		return;
	}
	Net_ctl(screen, "Scanning...", "bt-scan");

	BtDev all[BT_MAX];
	BtDev devs[BT_MAX];
	int total = Bt_list(all, BT_MAX);
	int n = 0;
	// los no emparejados se borraron antes del escaneo, asi que los que quedan son recientes
	for (int i=0; i<total; i++) if (all[i].seen || !all[i].paired) devs[n++] = all[i];
	if (n==0) {
		Cheats_message(screen, "No devices found.\nMake sure the device is\non and in pairing mode.", (char*[]){ "B","BACK", NULL });
		return;
	}

	OptItem items[BT_MAX];
	for (int i=0; i<n; i++) {
		memset(&items[i], 0, sizeof(OptItem));
		snprintf(items[i].name, sizeof(items[i].name), "%s", devs[i].name);
		snprintf(items[i].value, sizeof(items[i].value), "%s", devs[i].connected ? "Connected" : (devs[i].paired ? "Paired" : ""));
		items[i].nopill = 1;
	}

	OptState st = {0, 0};
	while (1) {
		int ev = Opt_run(screen, items, n, &st, 0);
		if (ev==OPT_BACK) return;
		if (ev!=OPT_CONFIRM) continue;

		BtDev* dev = &devs[st.selected];
		if (dev->connected) {
			Cheats_message(screen, "Already connected.", (char*[]){ "B","BACK", NULL });
			continue;
		}
		Bt_connect(screen, dev, 1);
		return;
	}
}

#define BT_POWER_TRY "n=0; while [ $n -lt 8 ]; do bluetoothctl power on >/dev/null 2>&1; bluetoothctl show 2>/dev/null | grep -q 'Powered: yes' && exit 0; n=$((n+1)); sleep 1; done; "
#define BT_ENABLE_CMD \
	"rfkill unblock bluetooth; systemctl start bluetooth-defaults; systemctl start bluetooth; sleep 1; " \
	BT_POWER_TRY \
	"systemctl restart bluetooth-defaults; sleep 2; systemctl restart bluetooth; sleep 2; " \
	BT_POWER_TRY \
	"exit 1"

static void Bt_publish(int on) {
	if (on) {
		FILE* f = fopen("/tmp/minui_bt_on", "w");
		if (f) fclose(f);
	}
	else unlink("/tmp/minui_bt_on");
}

// mode 0: desconectar; 1: olvidar (desemparejar); 2: conectar uno ya emparejado
static void Bt_deviceMenu(SDL_Surface* screen, int mode) {
	int forget = mode==1;
	if (!Bt_isOn()) {
		Cheats_message(screen, "Turn Bluetooth on first.", (char*[]){ "A","OKAY", NULL });
		return;
	}
	BtDev all[BT_MAX];
	int total = Bt_list(all, BT_MAX);
	BtDev devs[BT_MAX];
	int n = 0;
	for (int i=0; i<total; i++) {
		int ok = mode==1 ? (all[i].paired || all[i].connected) : (mode==2 ? (all[i].paired && !all[i].connected) : all[i].connected);
		if (ok) devs[n++] = all[i];
	}
	if (n==0) {
		Cheats_message(screen, mode==1 ? "No paired devices." : (mode==2 ? "No paired devices\nto connect." : "No connected devices."), (char*[]){ "A","OKAY", NULL });
		return;
	}

	OptItem items[BT_MAX];
	for (int i=0; i<n; i++) {
		memset(&items[i], 0, sizeof(OptItem));
		snprintf(items[i].name, sizeof(items[i].name), "%s", devs[i].name);
		snprintf(items[i].value, sizeof(items[i].value), "%s", devs[i].connected ? "Connected" : "Paired");
		items[i].nopill = 1;
	}

	OptState st = {0, 0};
	opt_title = mode==1 ? "Forget Device" : (mode==2 ? "Connect Device" : "Disconnect Device");
	while (1) {
		int ev = Opt_run(screen, items, n, &st, 0);
		if (ev==OPT_BACK) break;
		if (ev!=OPT_CONFIRM) continue;

		BtDev* dev = &devs[st.selected];
		char cmd[200];
		char msg[200];
		if (mode==2) {
			Bt_connect(screen, dev, 0);
			break;
		}
		if (forget) {
			snprintf(msg, sizeof(msg), "Forget %s?\n\nYou will need to pair\nit again.", dev->name);
			GFX_wrapText(font.medium, msg, SCALE1(240), 6);
			if (!Ra_confirm(screen, msg, "FORGET")) continue;
			snprintf(cmd, sizeof(cmd), "bluetoothctl disconnect %s; bluetoothctl untrust %s; bluetoothctl remove %s", dev->mac, dev->mac, dev->mac);
			Sys_busy(screen, "Forgetting...", cmd, 0);
			snprintf(msg, sizeof(msg), "%s\nwas forgotten.", dev->name);
		}
		else {
			snprintf(cmd, sizeof(cmd), "bluetoothctl disconnect %s", dev->mac);
			Sys_busy(screen, "Disconnecting...", cmd, 0);
			snprintf(msg, sizeof(msg), "%s\nwas disconnected.", dev->name);
		}
		GFX_wrapText(font.medium, msg, SCALE1(240), 4);
		Cheats_message(screen, msg, (char*[]){ "A","OKAY", NULL });
		break;
	}
	opt_title = NULL;
}

static void Bt_menu(SDL_Surface* screen) {
	OptState st = {0, 0};
	while (1) {
		int on = Bt_isOn();
		Bt_publish(on);

		OptItem items[5];
		memset(items, 0, sizeof(items));
		snprintf(items[0].name, sizeof(items[0].name), "Bluetooth");
		snprintf(items[0].value, sizeof(items[0].value), "%s", on ? "Enabled" : "Disabled");
		snprintf(items[0].desc, sizeof(items[0].desc), "%s", on ? "Bluetooth is on" : "Bluetooth is off. Paired devices connect automatically when you turn it on.");
		snprintf(items[1].name, sizeof(items[1].name), "Scan");
		snprintf(items[1].desc, sizeof(items[1].desc), "Search for nearby devices");
		snprintf(items[2].name, sizeof(items[2].name), "Connect Device");
		snprintf(items[2].desc, sizeof(items[2].desc), "Connect a device you already paired.");
		snprintf(items[3].name, sizeof(items[3].name), "Disconnect Device");
		snprintf(items[3].desc, sizeof(items[3].desc), "Disconnect a connected device but keep it paired.");
		snprintf(items[4].name, sizeof(items[4].name), "Forget Device");
		snprintf(items[4].desc, sizeof(items[4].desc), "Remove a paired device. You will need to pair it again.");

		int ev = Opt_run(screen, items, 5, &st, 1);
		if (ev==OPT_BACK) { Bt_publish(Bt_isOn()); return; }
		if (st.selected==0) {
			if (on) Sys_busy(screen, "Disabling Bluetooth...", "bluetoothctl power off", 0);
			else {
				Sys_busy(screen, "Enabling Bluetooth...", BT_ENABLE_CMD, 0);
				if (!Bt_isOn()) Cheats_message(screen, "Could not enable\nBluetooth.", (char*[]){ "A","OKAY", NULL });
				else Sys_busy(screen, "Connecting devices...", "sh " NETCTL_BIN " bt-autoconnect </dev/null >/dev/null 2>&1 &", 0);
			}
		}
		else if (ev==OPT_CONFIRM) {
			if (st.selected==1) Bt_scanMenu(screen);
			else if (st.selected==2) Bt_deviceMenu(screen, 2);
			else if (st.selected==3) Bt_deviceMenu(screen, 0);
			else Bt_deviceMenu(screen, 1);
		}
	}
}

// ---------------------------------------------------------------------------
// SSH y transferencia de archivos por HTTP
// ---------------------------------------------------------------------------

#define SSH_USER "root"
#define SSH_PASSWORD "rgb30"
#define HTTP_PORT 8080
#define HTTP_BIN SYSTEM_PATH "/bin/filesrv.elf"

#define SSH_PIDFILE "/storage/.ssh-rgb30/sshd.pid"

static void Net_ip(char* out, int cap) {
	out[0] = '\0';
	FILE* p = popen("ip -4 -o addr show wlan0 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -1", "r");
	if (!p) return;
	if (fgets(out, cap, p)) out[strcspn(out, "\r\n")] = '\0';
	pclose(p);
}

static int Ssh_isOn(void) {
	int on = 0;
	FILE* p = Sys_popen("[ -f " SSH_PIDFILE " ] && kill -0 $(cat " SSH_PIDFILE ") 2>/dev/null && echo 1");
	if (p) {
		char line[16] = {0};
		if (fgets(line, sizeof(line), p)) on = atoi(line)==1;
		pclose(p);
	}
	return on;
}

static void Ssh_set(SDL_Surface* screen, int on) {
	if (on) Net_ctl(screen, "Starting SSH...", "ssh-start");
	else Net_ctl(screen, "Stopping SSH...", "ssh-stop");
}

static int Http_isOn(void) {
	int on = 0;
	FILE* p = Sys_popen("pidof filesrv.elf >/dev/null 2>&1 && echo 1");
	if (p) {
		char line[16] = {0};
		if (fgets(line, sizeof(line), p)) on = atoi(line)==1;
		pclose(p);
	}
	return on;
}

static void Http_set(SDL_Surface* screen, int on) {
	if (on) Net_ctl(screen, "Starting server...", "http-start " SDCARD_PATH " " SHARED_USERDATA_PATH "/ra/ra.cfg");
	else Net_ctl(screen, "Stopping server...", "http-stop");
}

static void Net_showInfo(SDL_Surface* screen, int http) {
	char ip[40];
	Net_ip(ip, sizeof(ip));
	char msg[400];
	if (http) {
		if (ip[0]) snprintf(msg, sizeof(msg), "File transfer is on\n\nOpen this in your\nbrowser:\nhttp://%s:%d\n\nor http://%s:%d", NET_HOSTNAME, HTTP_PORT, ip, HTTP_PORT);
		else snprintf(msg, sizeof(msg), "File transfer is on\n\nConnect to Wi-Fi to get\nan address.");
	}
	else {
		if (ip[0]) snprintf(msg, sizeof(msg), "SSH is on\n\nName: %s\nUser: %s\nPassword: %s\n\nssh %s@%s\nssh %s@%s", NET_HOSTNAME, SSH_USER, SSH_PASSWORD, SSH_USER, NET_HOSTNAME, SSH_USER, ip);
		else snprintf(msg, sizeof(msg), "SSH is on\n\nName: %s\nUser: %s\nPassword: %s\n\nConnect to Wi-Fi to get\nan address.", NET_HOSTNAME, SSH_USER, SSH_PASSWORD);
	}
	Cheats_message(screen, msg, (char*[]){ "A","OKAY", NULL });
}

///////////////////////////////////////

#define TZ_PATH SHARED_USERDATA_PATH "/timezone"
#define TZ_DST_PATH SHARED_USERDATA_PATH "/timezone_dst"
#define TZ_ROOT "/usr/share/zoneinfo"

static int TZ_dstOff(void) {
	if (!exists(TZ_DST_PATH)) return 0;
	char b[16] = {0};
	getFile(TZ_DST_PATH, b, sizeof(b));
	return prefixMatch("off", b);
}
static void TZ_setDstOff(int off) {
	putFile(TZ_DST_PATH, off ? "off" : "auto");
}

static long TZ_offsetAt(time_t t) {
	struct tm lt;
	char z[16] = "+0000";
	if (localtime_r(&t, &lt)) strftime(z, sizeof(z), "%z", &lt);
	int sign = z[0]=='-' ? -1 : 1;
	int h = (z[1]-'0') * 10 + (z[2]-'0');
	int m = (z[3]-'0') * 10 + (z[4]-'0');
	return sign * (h * 3600 + m * 60);
}

static long TZ_standardOffset(void) {
	time_t now = time(NULL);
	struct tm* g = gmtime(&now);
	int year = g ? g->tm_year : 126;
	struct tm a, b;
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	a.tm_year = b.tm_year = year;
	a.tm_mday = b.tm_mday = 15;
	a.tm_hour = b.tm_hour = 12;
	a.tm_isdst = b.tm_isdst = -1;
	a.tm_mon = 0;
	b.tm_mon = 6;
	long o1 = TZ_offsetAt(mktime(&a));
	long o2 = TZ_offsetAt(mktime(&b));
	return o1<o2 ? o1 : o2;
}

static void TZ_fixed(long off, char* out, size_t cap) {
	long west = -off;
	const char* sign = west<0 ? "-" : "";
	long a = west<0 ? -west : west;
	long h = a / 3600, m = (a % 3600) / 60;
	if (m) snprintf(out, cap, "UTC%s%ld:%02ld", sign, h, m);
	else snprintf(out, cap, "UTC%s%ld", sign, h);
}

static void TZ_apply(void) {
	char name[128] = {0};
	if (exists(TZ_PATH)) {
		getFile(TZ_PATH, name, sizeof(name));
		trimTrailingNewlines(name);
	}
	if (name[0]) {
		setenv("TZ", name, 1);
		tzset();
		if (TZ_dstOff()) {
			char fx[32];
			TZ_fixed(TZ_standardOffset(), fx, sizeof(fx));
			setenv("TZ", fx, 1);
			tzset();
		}
	}
	else {
		unsetenv("TZ");
		tzset();
	}
	{
		char* cur = getenv("TZ");
		putFile(SHARED_USERDATA_PATH "/timezone_tz", cur ? cur : "");
	}
}

static void TZ_fmt(long off, char* out, size_t cap) {
	char sign = off<0 ? '-' : '+';
	long a = off<0 ? -off : off;
	snprintf(out, cap, "UTC%c%02ld:%02ld", sign, a / 3600, (a % 3600) / 60);
}

static void TZ_label(char* out, size_t cap) {
	TZ_fmt(TZ_offsetAt(time(NULL)), out, cap);
}

typedef struct TzEntry {
	char* id;
	long off;
} TzEntry;

static void TZ_scan(const char* rel, char*** list, int* n, int* cap, int depth) {
	char dir[300];
	snprintf(dir, sizeof(dir), "%s/%s", TZ_ROOT, rel);
	DIR* dh = opendir(dir);
	if (!dh) return;
	struct dirent* dp;
	while ((dp = readdir(dh))!=NULL) {
		if (dp->d_name[0]=='.') continue;
		char child[200];
		snprintf(child, sizeof(child), "%s/%s", rel, dp->d_name);
		char full[512];
		snprintf(full, sizeof(full), "%s/%s", TZ_ROOT, child);
		struct stat st;
		if (stat(full, &st)!=0) continue;
		if (S_ISDIR(st.st_mode)) {
			if (depth<3) TZ_scan(child, list, n, cap, depth+1);
		}
		else if (S_ISREG(st.st_mode) && !strchr(dp->d_name, '.')) {
			if (*n>=*cap) {
				*cap = *cap ? *cap * 2 : 128;
				*list = realloc(*list, sizeof(char*) * (*cap));
			}
			(*list)[(*n)++] = strdup(child);
		}
	}
	closedir(dh);
}

static int TZ_cmp(const void* a, const void* b) {
	const TzEntry* x = a;
	const TzEntry* y = b;
	if (x->off!=y->off) return x->off<y->off ? -1 : 1;
	return strcmp(x->id, y->id);
}

static int TZ_load(TzEntry** out) {
	static const char* areas[] = { "Africa", "America", "Antarctica", "Arctic", "Asia", "Atlantic", "Australia", "Europe", "Indian", "Pacific" };
	char** list = NULL;
	int n = 0, cap = 0;
	for (size_t i=0; i<sizeof(areas)/sizeof(areas[0]); i++) TZ_scan(areas[i], &list, &n, &cap, 1);
	if (n>=cap) {
		cap = cap ? cap * 2 : 128;
		list = realloc(list, sizeof(char*) * cap);
	}
	list[n++] = strdup("UTC");
	TzEntry* entries = malloc(sizeof(TzEntry) * n);
	int dst_off = TZ_dstOff();
	for (int i=0; i<n; i++) {
		entries[i].id = list[i];
		setenv("TZ", list[i], 1);
		tzset();
		entries[i].off = dst_off ? TZ_standardOffset() : TZ_offsetAt(time(NULL));
	}
	free(list);
	TZ_apply();
	qsort(entries, n, sizeof(TzEntry), TZ_cmp);
	*out = entries;
	return n;
}

static void TimeZone_list(SDL_Surface* screen) {
	TzEntry* zones = NULL;
	int n = TZ_load(&zones);
	if (n==0) {
		Cheats_message(screen, "No time zones found.", (char*[]){ "B","BACK", NULL });
		return;
	}
	OptItem* items = calloc(n, sizeof(OptItem));
	char cur[128] = {0};
	if (exists(TZ_PATH)) {
		getFile(TZ_PATH, cur, sizeof(cur));
		trimTrailingNewlines(cur);
	}
	int selected = 0;
	for (int i=0; i<n; i++) {
		TZ_fmt(zones[i].off, items[i].value, sizeof(items[i].value));
		items[i].nopill = 1;
		if (strcmp(zones[i].id, cur)==0) selected = i;
	}

	OptState st = {selected, 0};
	while (1) {
		for (int i=0; i<n; i++) {
			char shown[160];
			snprintf(shown, sizeof(shown), "%s", zones[i].id);
			for (char* c=shown; *c; c++) if (*c=='_') *c = ' ';
			snprintf(items[i].name, sizeof(items[i].name), "%s%s", strcmp(zones[i].id, cur)==0 ? "• " : "", shown);
		}
		int ev = Opt_run(screen, items, n, &st, 0);
		if (ev==OPT_BACK) break;
		if (ev==OPT_CONFIRM) {
			snprintf(cur, sizeof(cur), "%s", zones[st.selected].id);
			putFile(TZ_PATH, cur);
			TZ_apply();
		}
	}
	free(items);
	for (int i=0; i<n; i++) free(zones[i].id);
	free(zones);
}

static void TimeZone_menu(SDL_Surface* screen) {
	OptState st = {0, 0};
	while (1) {
		OptItem items[2];
		memset(items, 0, sizeof(items));
		char zone[128] = {0};
		if (exists(TZ_PATH)) { getFile(TZ_PATH, zone, sizeof(zone)); trimTrailingNewlines(zone); }
		for (char* c=zone; *c; c++) if (*c=='_') *c = ' ';
		snprintf(items[0].name, sizeof(items[0].name), "Zone");
		snprintf(items[0].desc, sizeof(items[0].desc), "%s", zone[0] ? zone : "System default (UTC)");
		snprintf(items[1].name, sizeof(items[1].name), "Daylight Saving");
		snprintf(items[1].value, sizeof(items[1].value), "%s", TZ_dstOff() ? "Off" : "Auto");
		snprintf(items[1].desc, sizeof(items[1].desc), "Auto follows the zone rules. Off always uses standard time.");

		int ev = Opt_run(screen, items, 2, &st, 1);
		if (ev==OPT_BACK) break;
		if (st.selected==0) {
			if (ev==OPT_CONFIRM) TimeZone_list(screen);
		}
		else {
			TZ_setDstOff(!TZ_dstOff());
			TZ_apply();
		}
	}
}

static int Pico_isOn(void);
static void Pico_setOn(int on);
static int Clock_is24(void);
static void Clock_set24(int is24);

static int mode_changed = 0;

#define RA_DIR_PATH SHARED_USERDATA_PATH "/ra"
#define RA_CFG_FILE RA_DIR_PATH "/ra.cfg"
#define RA_PENDING_FILE RA_DIR_PATH "/pending.txt"

typedef struct RaCfg {
	int enabled;
	int encore;
	char user[64];
	char token[128];
	char apikey[80]; // clave de la Web API (se escribe a mano en ra.cfg)
} RaCfg;

static void RaCfg_read(RaCfg* c) {
	memset(c, 0, sizeof(*c));
	FILE* f = fopen(RA_CFG_FILE, "r");
	if (!f) return;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		char* eq = strchr(line, '=');
		if (!eq) continue;
		*eq++ = '\0';
		if (!strcmp(line, "enabled")) c->enabled = atoi(eq);
		else if (!strcmp(line, "encore")) c->encore = atoi(eq);
		else if (!strcmp(line, "user")) snprintf(c->user, sizeof(c->user), "%s", eq);
		else if (!strcmp(line, "token")) snprintf(c->token, sizeof(c->token), "%s", eq);
		else if (!strcmp(line, "apikey")) snprintf(c->apikey, sizeof(c->apikey), "%s", eq);
	}
	fclose(f);
}

static void RaCfg_write(const RaCfg* c) {
	mkdir(RA_DIR_PATH, 0755);
	mkdir(RA_DIR_PATH "/cache", 0755);
	FILE* f = fopen(RA_CFG_FILE, "w");
	if (!f) return;
	fprintf(f, "enabled=%d\nencore=%d\nuser=%s\ntoken=%s\n", c->enabled, c->encore, c->user, c->token);
	if (c->apikey[0]) fprintf(f, "apikey=%s\n", c->apikey);
	fclose(f);
	sync();
}

static int Ra_pendingCount(void) {
	FILE* f = fopen(RA_PENDING_FILE, "r");
	if (!f) return 0;
	int n = 0;
	char line[160];
	while (fgets(line, sizeof(line), f)) if (line[0]>='0' && line[0]<='9') n++;
	fclose(f);
	return n;
}

static int Ra_jsonString(const char* json, const char* key, char* out, size_t cap) {
	char pat[48];
	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	const char* p = strstr(json, pat);
	if (!p) return 0;
	p += strlen(pat);
	size_t n = 0;
	while (*p && *p!='"' && n+1<cap) {
		if (*p=='\\' && p[1]) p++;
		out[n++] = *p++;
	}
	out[n] = '\0';
	return n>0;
}

static void Ra_loginBody(SDL_Surface* screen) {
	if (!Smart_acquire(screen, "ra", "Turn Wi-Fi on\nto log in.")) return;
	char user[64] = {0};
	char pass[96] = {0};
	if (!Kb_run(screen, "RetroAchievements Username", user, 40)) return;
	if (!user[0]) return;
	if (!Kb_run(screen, "RetroAchievements Password", pass, 80)) return;
	if (!pass[0]) return;

	char uq[200], pq[300];
	Sys_quote(user, uq, sizeof(uq));
	Sys_quote(pass, pq, sizeof(pq));
	char cmd[900];
	snprintf(cmd, sizeof(cmd),
		"rm -f /tmp/ra_login.json; curl -s --connect-timeout 8 --max-time 20 -d r=login2 --data-urlencode u=%s --data-urlencode p=%s https://retroachievements.org/dorequest.php -o /tmp/ra_login.json",
		uq, pq);
	Sys_busy(screen, "Logging in...", cmd, 0);

	char* body = NULL;
	FILE* f = fopen("/tmp/ra_login.json", "rb");
	if (f) {
		fseek(f, 0, SEEK_END);
		long sz = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (sz>0 && sz<65536) {
			body = malloc(sz+1);
			if (body) { if (fread(body, 1, sz, f)!=(size_t)sz) { free(body); body = NULL; } else body[sz] = '\0'; }
		}
		fclose(f);
	}
	unlink("/tmp/ra_login.json");

	if (!body) {
		Cheats_message(screen, "Could not reach\nRetroAchievements.", (char*[]){ "A","OKAY", NULL });
		return;
	}
	char name[64] = {0};
	char token[128] = {0};
	if (!strstr(body, "\"Success\":true") || !Ra_jsonString(body, "User", name, sizeof(name)) || !Ra_jsonString(body, "Token", token, sizeof(token))) {
		Cheats_message(screen, "Login failed.\nCheck username\nand password.", (char*[]){ "A","OKAY", NULL });
		free(body);
		return;
	}

	mkdir(RA_DIR_PATH, 0755);
	mkdir(RA_DIR_PATH "/cache", 0755);
	char clean[96];
	size_t n = 0;
	for (size_t i=0; name[i] && n<sizeof(clean)-1; i++) {
		char c = name[i];
		clean[n++] = ((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_') ? c : '_';
	}
	clean[n] = '\0';
	char path[300];
	snprintf(path, sizeof(path), RA_DIR_PATH "/cache/login2_%s.json", clean);
	FILE* o = fopen(path, "wb");
	if (o) { fwrite(body, 1, strlen(body), o); fclose(o); }
	free(body);

	RaCfg c;
	RaCfg_read(&c);
	c.enabled = 1;
	snprintf(c.user, sizeof(c.user), "%s", name);
	snprintf(c.token, sizeof(c.token), "%s", token);
	RaCfg_write(&c);

	char msg[200];
	snprintf(msg, sizeof(msg), "Logged in as\n%s", name);
	Cheats_message(screen, msg, (char*[]){ "A","OKAY", NULL });
}

static void Ra_login(SDL_Surface* screen) {
	Ra_loginBody(screen);
	Smart_release("ra");
}

#define RA_SYNC_SCRIPT \
	"D=" RA_DIR_PATH "; L=$D/pending.txt; [ -s \"$L\" ] || exit 0; command -v md5sum >/dev/null || exit 1; " \
	"user=$(sed -n 's/^user=//p' $D/ra.cfg); token=$(sed -n 's/^token=//p' $D/ra.cfg); [ -n \"$user\" ] || exit 1; : > $L.new; " \
	"while read a w h; do o=$(( $(date +%s) - w )); [ $o -lt 1 ] && o=1; " \
	"v=$(printf '%s' \"${a}${user}0${a}${o}\" | md5sum | cut -d' ' -f1); m=''; [ \"$h\" != '-' ] && m=\"&m=$h\"; " \
	"r=$(curl -s -A 'MinUI-RGB30/1.0 rcheevos/11.6.0' --connect-timeout 6 --max-time 15 -d \"r=awardachievement&u=$user&t=$token&a=$a&h=0&o=$o&v=$v$m\" https://retroachievements.org/dorequest.php); " \
	"case \"$r\" in *'\"Success\":true'*|*'already has'*) ;; *) echo \"$a $w $h\" >> $L.new ;; esac; done < $L; mv $L.new $L; [ -s $L ] || rm -f $L"

static void Ra_sync(SDL_Surface* screen) {
	int before = Ra_pendingCount();
	if (before==0) {
		Cheats_message(screen, "Nothing to sync.", (char*[]){ "A","OKAY", NULL });
		return;
	}
	if (!Smart_acquire(screen, "ra", "Turn Wi-Fi on\nto sync.")) return;
	Sys_busy(screen, "Syncing...", RA_SYNC_SCRIPT, 0);
	Smart_release("ra");
	int after = Ra_pendingCount();
	char msg[120];
	if (after==0) snprintf(msg, sizeof(msg), "%d achievement%s synced.", before, before==1?"":"s");
	else snprintf(msg, sizeof(msg), "%d synced, %d pending.", before-after, after);
	Cheats_message(screen, msg, (char*[]){ "A","OKAY", NULL });
}

static int Ra_confirm(SDL_Surface* screen, char* msg, char* yes_label) {
	int dirty = 1;
	while (1) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_A)) return 1;
		if (PAD_justPressed(BTN_B)) return 0;
		PWR_update(&dirty, NULL, NULL, NULL);
		if (Mu_hookWake(screen, &dirty)) continue;
		if (dirty) {
			GFX_clear(screen);
			GFX_blitMessage(font.medium, msg, screen, &(SDL_Rect){0,SCALE1(PADDING),screen->w,screen->h-SCALE1(PILL_SIZE+PADDING)});
			GFX_blitButtonGroup((char*[]){ "B","CANCEL","A",yes_label, NULL }, 1, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
}

static void Ra_menu(SDL_Surface* screen) {
	OptState st = {0, 0};
	enum { ID_ENABLE, ID_ENCORE, ID_ACCOUNT, ID_PENDING, ID_LOGOUT };
	while (1) {
		RaCfg c;
		RaCfg_read(&c);
		int logged = c.user[0] && c.token[0];
		int pending = Ra_pendingCount();

		OptItem items[8];
		int ids[8];
		memset(items, 0, sizeof(items));
		int n = 0;
		snprintf(items[n].name, sizeof(items[n].name), "Achievements");
		snprintf(items[n].value, sizeof(items[n].value), "%s", c.enabled ? "On" : "Off");
		snprintf(items[n].desc, sizeof(items[n].desc), "Track achievements while you play. Works offline too.");
		ids[n++] = ID_ENABLE;
		snprintf(items[n].name, sizeof(items[n].name), "Encore Mode");
		snprintf(items[n].value, sizeof(items[n].value), "%s", c.encore ? "On" : "Off");
		snprintf(items[n].desc, sizeof(items[n].desc), "Show notifications again for achievements you have already unlocked.");
		ids[n++] = ID_ENCORE;
		snprintf(items[n].name, sizeof(items[n].name), "Account");
		if (logged) snprintf(items[n].desc, sizeof(items[n].desc), "Logged in as %s. Press A to log in with another account.", c.user);
		else snprintf(items[n].desc, sizeof(items[n].desc), "Log in with your RetroAchievements account.");
		ids[n++] = ID_ACCOUNT;
		snprintf(items[n].name, sizeof(items[n].name), "Pending Unlocks");
		snprintf(items[n].desc, sizeof(items[n].desc), "Achievements earned offline: %d. Press A to send them now.", pending);
		ids[n++] = ID_PENDING;
		if (logged) {
			snprintf(items[n].name, sizeof(items[n].name), "Log Out");
			snprintf(items[n].desc, sizeof(items[n].desc), "Forget this account on the device.");
			ids[n++] = ID_LOGOUT;
		}

		opt_title = "RetroAchievements";
		int ev = Opt_run(screen, items, n, &st, 1);
		opt_title = NULL;
		if (ev==OPT_BACK) return;

		switch (ids[st.selected]) {
		case ID_ENABLE:
			if (!logged) {
				Cheats_message(screen, "Log in first.", (char*[]){ "A","OKAY", NULL });
				continue;
			}
			c.enabled = !c.enabled;
			RaCfg_write(&c);
			break;
		case ID_ENCORE:
			c.encore = !c.encore;
			RaCfg_write(&c);
			break;
		case ID_ACCOUNT:
			if (ev==OPT_CONFIRM) Ra_login(screen);
			break;
		case ID_PENDING:
			if (ev==OPT_CONFIRM) Ra_sync(screen);
			break;
		case ID_LOGOUT:
			if (ev==OPT_CONFIRM) {
				c.enabled = 0;
				c.user[0] = '\0';
				c.token[0] = '\0';
				RaCfg_write(&c);
				Cheats_message(screen, "Logged out.", (char*[]){ "A","OKAY", NULL });
				st.selected = 0;
			}
			break;
		}
	}
}

// ---------------------------------------------------------------------------
// Estado de servicios en segundo plano (SSH y File Transfer)
// ---------------------------------------------------------------------------

static int net_ssh = 0;
static int net_http = 0;
static int net_sleep_applied = 0;

// Online updater (see updater.sh): the flag file exists while a newer release is available
#define UPD_BIN SYSTEM_PATH "/bin/updater.sh"
#define UPD_FLAG "/tmp/maxui_update_available"
#define UPD_DIR "/tmp/maxui_update"
#define UPD_INFO UPD_DIR "/info.txt"
#define UPD_NOTES UPD_DIR "/notes.txt"
#define UPD_RESULT UPD_DIR "/result"
#define UPD_ZIP SDCARD_PATH "/MaxUI.zip"
#define UPD_PART UPD_ZIP ".part"
static int upd_seen = 0;
static int Upd_available(void) { return access(UPD_FLAG, F_OK)==0; }

static int Pid_alive(const char* file, const char* comm) {
	FILE* f = fopen(file, "r");
	int pid = 0;
	if (!f) return 0;
	if (fscanf(f, "%d", &pid)!=1) pid = 0;
	fclose(f);
	if (pid<=1 || kill(pid, 0)!=0) return 0;
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/comm", pid);
	f = fopen(path, "r");
	if (!f) return 0;
	char name[64] = {0};
	if (fgets(name, sizeof(name), f)) {}
	fclose(f);
	name[strcspn(name, "\r\n")] = '\0';
	return strncmp(name, comm, 15)==0;
}

// mientras SSH o File Transfer estan activos la pantalla puede apagarse,
// pero la consola no se apaga por inactividad (ver PWR_setKeepAlive en api.c)
extern void PWR_setKeepAlive(int on);
static void Net_syncSleep(void) {
	int want = net_ssh || net_http;
	if (want!=net_sleep_applied) {
		PWR_setKeepAlive(want);
		net_sleep_applied = want;
	}
}

static void Net_poll(int* dirty, int force) {
	static uint32_t last = 0;
	uint32_t now = SDL_GetTicks();
	if (!force && last && now-last<2000) return;
	last = now;
	int ssh = Pid_alive(SSH_PIDFILE, "sshd");
	int http = Pid_alive("/tmp/filesrv.pid", "filesrv.elf");
	int upd = Upd_available();
	if (upd!=upd_seen) {
		upd_seen = upd;
		if (dirty) *dirty = 1;
	}
	if (ssh!=net_ssh || http!=net_http) {
		net_ssh = ssh;
		net_http = http;
		if (dirty) *dirty = 1;
	}
	Net_syncSleep();
}

static int Mode_get(void);
static void Mode_set(int mode);
static void Conn_menu(SDL_Surface* screen) {
	OptState st = {0, 0};
	while (1) {
		OptItem items[2];
		memset(items, 0, sizeof(items));
		snprintf(items[0].name, sizeof(items[0].name), "Wi-Fi");
		snprintf(items[0].desc, sizeof(items[0].desc), "Networks, SSH and File Transfer. Wi-Fi: %s.", Wifi_mode()==0 ? "Smart" : (Wifi_mode()==1 ? "Enabled" : "Disabled"));
		snprintf(items[1].name, sizeof(items[1].name), "Bluetooth");
		snprintf(items[1].desc, sizeof(items[1].desc), "Pair and connect Bluetooth devices. Bluetooth is %s.", Bt_isOn() ? "on" : "off");
		opt_title = "Connectivity";
		int ev = Opt_run(screen, items, 2, &st, 1);
		opt_title = NULL;
		if (ev==OPT_BACK) return;
		if (ev==OPT_CONFIRM) { if (st.selected==0) Wifi_menu(screen); else Bt_menu(screen); }
	}
}

// ---------------------------------------------------------------------------
// Online updater: "Version" entry of MaxUI Options.
// updater.sh looks for the latest GitHub release, downloads MaxUI-update.zip to the SD root
// as MaxUI.zip (the boot installer unzips it) and MaxUI restarts the console.
// ---------------------------------------------------------------------------

static void Upd_installed(char* out, size_t cap) {
	out[0] = '\0';
	if (exists(ROOT_SYSTEM_PATH "version.txt")) {
		char buf[128] = {0};
		getFile(ROOT_SYSTEM_PATH "version.txt", buf, sizeof(buf));
		buf[strcspn(buf, "\r\n")] = '\0';
		char* p = buf;
		while (*p==' ' || *p=='\t') p++;
		if ((*p=='v' || *p=='V') && isdigit((unsigned char)p[1])) p++;
		snprintf(out, cap, "%s", p);
	}
	if (!out[0]) snprintf(out, cap, "unknown");
}

static int Upd_info(const char* key, char* out, size_t cap) {
	out[0] = '\0';
	FILE* f = fopen(UPD_INFO, "r");
	if (!f) return 0;
	char line[256];
	size_t kl = strlen(key);
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, key, kl) && line[kl]=='=') { snprintf(out, cap, "%s", line + kl + 1); break; }
	}
	fclose(f);
	return out[0] != '\0';
}

static long long Upd_fileSize(const char* path) {
	struct stat sb;
	return stat(path, &sb)==0 ? (long long)sb.st_size : 0;
}

static pid_t Upd_spawn(const char* verb, const char* arg) {
	pid_t pid = fork();
	if (pid==0) {
		setpgid(0, 0); // own process group: cancelling kills curl too
		int fd = open("/dev/null", O_RDWR);
		if (fd>=0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd>2) close(fd); }
		if (arg) execlp("sh", "sh", UPD_BIN, verb, arg, (char*)NULL);
		else execlp("sh", "sh", UPD_BIN, verb, (char*)NULL);
		_exit(127);
	}
	if (pid>0) setpgid(pid, pid);
	return pid;
}

// runs updater.sh in the background while showing msg (and a progress bar when total>0); B cancels.
// returns the exit code of the script, or -1 if cancelled
static int Upd_run(SDL_Surface* screen, const char* verb, const char* arg, const char* msg, long long total) {
	pid_t pid = Upd_spawn(verb, arg);
	if (pid<=0) return 4;
	int dirty = 1, last_pct = -1, rc = -1, done = 0;
	unsigned long next_poll = 0;
	while (!quit && !done) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_B)) break;
		int st = 0;
		if (waitpid(pid, &st, WNOHANG)==pid) {
			done = 1;
			rc = WIFEXITED(st) ? WEXITSTATUS(st) : 4;
			break;
		}
		PWR_update(&dirty, NULL, NULL, NULL);
		unsigned long now = SDL_GetTicks();
		int pct = last_pct;
		if (total>0 && now>=next_poll) {
			next_poll = now + 250;
			long long got = Upd_fileSize(UPD_PART);
			if (!got) got = Upd_fileSize(UPD_ZIP);
			pct = (int)(got * 100 / total);
			if (pct>100) pct = 100;
			if (pct!=last_pct) { last_pct = pct; dirty = 1; }
		}
		if (dirty) {
			GFX_clear(screen);
			GFX_blitMessage(font.large, (char*)msg, screen, &(SDL_Rect){0, 0, screen->w, total>0 ? screen->h*45/100 : screen->h});
			if (total>0) {
				int bw = screen->w - SCALE1(80);
				int bx = (screen->w - bw) / 2;
				int by = screen->h*50/100;
				int bh = SCALE1(PILL_SIZE);
				GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){bx, by, bw, bh});
				int fw = bw * (last_pct<0 ? 0 : last_pct) / 100;
				if (fw>0) GFX_blitPill(ASSET_WHITE_PILL, screen, &(SDL_Rect){bx, by, fw<bh ? bh : fw, bh});
				char pc[16];
				snprintf(pc, sizeof(pc), "%d%%", last_pct<0 ? 0 : last_pct);
				SDL_Surface* txt = TTF_RenderUTF8_Blended(font.large, pc, COLOR_WHITE);
				if (txt) {
					SDL_BlitSurface(txt, NULL, screen, &(SDL_Rect){(screen->w - txt->w)/2, by + bh + SCALE1(10)});
					SDL_FreeSurface(txt);
				}
			}
			GFX_blitButtonGroup((char*[]){ "B","CANCEL", NULL }, 0, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	if (!done) {
		kill(-pid, SIGKILL);
		waitpid(pid, NULL, 0);
		return -1;
	}
	return rc;
}

// countdown, then reboot (the boot installer unzips MaxUI.zip); B postpones: it installs on the next boot
static void Upd_restart(SDL_Surface* screen) {
	unsigned long t0 = SDL_GetTicks();
	int dirty = 1, last = -1, go = 0;
	while (!quit) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_B)) return;
		int left = 5 - (int)((SDL_GetTicks() - t0) / 1000);
		if (PAD_justPressed(BTN_A) || left<=0) { go = 1; break; }
		PWR_update(&dirty, NULL, NULL, NULL);
		if (left!=last) { last = left; dirty = 1; }
		if (dirty) {
			char msg[96];
			snprintf(msg, sizeof(msg), "Update downloaded.\n\nRestarting in %d...", left);
			GFX_clear(screen);
			GFX_blitMessage(font.large, msg, screen, &(SDL_Rect){0, 0, screen->w, screen->h});
			GFX_blitButtonGroup((char*[]){ "B","LATER","A","NOW", NULL }, 1, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	if (!go || quit) return;
	GFX_clear(screen);
	GFX_blitMessage(font.large, "Restarting...", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
	GFX_flip(screen);
	system("sync; reboot >/dev/null 2>&1");
	unsigned long t1 = SDL_GetTicks();
	while (!quit && SDL_GetTicks() - t1 < 30000) {
		GFX_startFrame();
		PAD_poll();
		GFX_sync();
	}
}

#define UPD_MAX_LINES 96
typedef struct UpdLine {
	char text[200];
	int first; // first line of a note: draws the bullet
} UpdLine;

// "Update available" screen: title, release notes as a bulleted tiny-font list (left aligned, scrollable), buttons.
// returns 1 if the user chose UPDATE
static int Upd_confirm(SDL_Surface* screen, const char* cur, const char* latest) {
	char title[96];
	snprintf(title, sizeof(title), "Update available");
	char vline[160];
	snprintf(vline, sizeof(vline), "%s > %s", cur, latest[0] ? latest : "?");

	int bullet_w = 0;
	TTF_SizeUTF8(font.tiny, "\xE2\x80\xA2 ", &bullet_w, NULL);
	int area_x = SCALE1(PADDING + BUTTON_PADDING);
	int text_w = screen->w - area_x - SCALE1(PADDING + 20) - bullet_w;

	UpdLine* lines = calloc(UPD_MAX_LINES, sizeof(UpdLine));
	if (!lines) return 0;
	int n = 0;
	FILE* nf = fopen(UPD_NOTES, "r");
	if (nf) {
		char raw[256];
		while (n<UPD_MAX_LINES && fgets(raw, sizeof(raw), nf)) {
			raw[strcspn(raw, "\r\n")] = '\0';
			char* p = raw;
			if (p[0]=='-' && p[1]==' ') p += 2;
			while (*p==' ') p++;
			if (!*p) continue;
			char buf[256];
			snprintf(buf, sizeof(buf), "%s", p);
			GFX_wrapText(font.tiny, buf, text_w, 6);
			int first = 1;
			char* seg = buf;
			while (seg && n<UPD_MAX_LINES) {
				char* nl = strchr(seg, '\n');
				if (nl) *nl = '\0';
				snprintf(lines[n].text, sizeof(lines[n].text), "%s", seg);
				lines[n].first = first;
				first = 0;
				n++;
				seg = nl ? nl + 1 : NULL;
			}
		}
		fclose(nf);
	}
	if (n==0) {
		snprintf(lines[0].text, sizeof(lines[0].text), "No release notes.");
		lines[0].first = 0;
		n = 1;
	}

	int lh = TTF_FontLineSkip(font.tiny) + SCALE1(2);
	int top_y = SCALE1(PADDING + PILL_SIZE + 10);
	int bottom_y = screen->h - SCALE1(PADDING + PILL_SIZE + 10);
	int visible = (bottom_y - top_y - lh) / lh; // one line is used by the version
	if (visible<1) visible = 1;
	int offset = 0, dirty = 1, result = 0;

	while (!quit) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_A)) { result = 1; break; }
		if (PAD_justPressed(BTN_B)) break;
		int max_off = n>visible ? n - visible : 0;
		if (PAD_justRepeated(BTN_UP) && offset>0) { offset--; dirty = 1; }
		else if (PAD_justRepeated(BTN_DOWN) && offset<max_off) { offset++; dirty = 1; }
		else if (PAD_justRepeated(BTN_L1) && offset>0) { offset = MAX(0, offset - visible); dirty = 1; }
		else if (PAD_justRepeated(BTN_R1) && offset<max_off) { offset = MIN(max_off, offset + visible); dirty = 1; }
		PWR_update(&dirty, NULL, NULL, NULL);
		if (dirty) {
			GFX_clear(screen);
			int hw_w = GFX_blitHardwareGroup(screen, 0);
			char tbuf[200];
			int title_max = screen->w - SCALE1(PADDING * 2) - hw_w;
			int tw = GFX_truncateText(font.large, title, tbuf, title_max, SCALE1(BUTTON_PADDING*2));
			tw = MIN(title_max, tw);
			SDL_Surface* tt = TTF_RenderUTF8_Blended(font.large, tbuf, COLOR_WHITE);
			GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){SCALE1(PADDING), SCALE1(PADDING), tw, SCALE1(PILL_SIZE)});
			if (tt) {
				SDL_BlitSurface(tt, &(SDL_Rect){0, 0, tw - SCALE1(BUTTON_PADDING*2), tt->h}, screen, &(SDL_Rect){SCALE1(PADDING+BUTTON_PADDING), SCALE1(PADDING+4)});
				SDL_FreeSurface(tt);
			}
			SDL_Surface* vt = TTF_RenderUTF8_Blended(font.tiny, vline, COLOR_LIGHT_TEXT);
			if (vt) {
				SDL_BlitSurface(vt, NULL, screen, &(SDL_Rect){area_x, top_y});
				SDL_FreeSurface(vt);
			}
			int y = top_y + lh;
			for (int i=offset; i<n && i<offset+visible; i++, y += lh) {
				if (lines[i].first) {
					SDL_Surface* b = TTF_RenderUTF8_Blended(font.tiny, "\xE2\x80\xA2", COLOR_WHITE);
					if (b) { SDL_BlitSurface(b, NULL, screen, &(SDL_Rect){area_x, y}); SDL_FreeSurface(b); }
				}
				if (lines[i].text[0]) {
					SDL_Surface* t = TTF_RenderUTF8_Blended(font.tiny, lines[i].text, COLOR_WHITE);
					if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){area_x + bullet_w, y}); SDL_FreeSurface(t); }
				}
			}
			int sx = screen->w - SCALE1(PADDING + 14);
			if (offset>0) GFX_blitAsset(ASSET_SCROLL_UP, NULL, screen, &(SDL_Rect){sx, top_y});
			if (offset<max_off) GFX_blitAsset(ASSET_SCROLL_DOWN, NULL, screen, &(SDL_Rect){sx, bottom_y - SCALE1(10)});
			GFX_blitButtonGroup((char*[]){ "B","CANCEL","A","UPDATE", NULL }, 1, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	free(lines);
	return result;
}

static void Upd_menu(SDL_Surface* screen) {
	char cur[64];
	Upd_installed(cur, sizeof(cur));

	if (!Upd_available()) {
		if (!Smart_acquire(screen, "update", "Connect to Wi-Fi first.")) return;
		int rc = Upd_run(screen, "check", "force", "Checking for updates...", 0);
		Smart_release("update");
		if (rc==-1 || quit) return;
		char res[32] = {0};
		if (exists(UPD_RESULT)) { getFile(UPD_RESULT, res, sizeof(res)); res[strcspn(res, "\r\n")] = '\0'; }
		if (strcmp(res, "ok")!=0) {
			Cheats_message(screen, "Could not check for\nupdates. Try again\nlater.", (char*[]){ "A","OKAY", NULL });
			return;
		}
		if (!Upd_available()) {
			char msg[160];
			snprintf(msg, sizeof(msg), "You have the latest\nversion.\n\nVersion %s", cur);
			Cheats_message(screen, msg, (char*[]){ "A","OKAY", NULL });
			return;
		}
	}

	char latest[64] = {0}, size_s[32] = {0};
	Upd_info("latest", latest, sizeof(latest));
	Upd_info("size", size_s, sizeof(size_s));
	long long total = atoll(size_s);

	if (!Upd_confirm(screen, cur, latest)) return;

	int chg = 0, lvl = 100;
	PLAT_getBatteryStatus(&chg, &lvl);
	if (!chg && lvl<=20) {
		Cheats_message(screen, "Battery too low.\nConnect the charger\nto update.", (char*[]){ "A","OKAY", NULL });
		return;
	}

	if (!Smart_acquire(screen, "update", "Connect to Wi-Fi first.")) return;
	int rc = Upd_run(screen, "download", NULL, "Downloading update...", total);
	Smart_release("update");
	if (rc==-1 || quit) return;
	if (rc==0 || rc==7) {
		if (rc==7) Cheats_message(screen, "An update is already\nwaiting to be\ninstalled.", (char*[]){ "A","OKAY", NULL });
		Upd_restart(screen);
		return;
	}
	if (rc==2) Cheats_message(screen, "Not enough free space\non the SD card.", (char*[]){ "A","OKAY", NULL });
	else if (rc==3) Cheats_message(screen, "The download is\ncorrupt. Try again.", (char*[]){ "A","OKAY", NULL });
	else Cheats_message(screen, "Could not download\nthe update. Check\nyour Wi-Fi.", (char*[]){ "A","OKAY", NULL });
}

extern int GFX_batteryPercentOn(void); // api.c
extern void GFX_batteryPercentSet(int on);
static int Mu_hintOn(void);
static void Mu_hintSet(int on);
static void Options_open(SDL_Surface* screen) {
	OptItem items[11];
	PWR_disableAutosleep();
	int start_mode = Mode_get();

	OptState st = {0, 0};
	while (1) {
		memset(items, 0, sizeof(items));
		snprintf(items[0].name, sizeof(items[0].name), "System Mode");
		snprintf(items[0].value, sizeof(items[0].value), "%s", Mode_get()==2 ? "RA" : (Mode_get()==1 ? "Pico-8" : "MinUI"));
		snprintf(items[0].desc, sizeof(items[0].desc), "MinUI: normal home. Pico-8: your Pico-8 games in a grid. RA: your RetroAchievements profile and recent games.");
		snprintf(items[1].name, sizeof(items[1].name), "Connectivity");
		snprintf(items[1].desc, sizeof(items[1].desc), "Wi-Fi and Bluetooth.");
		snprintf(items[2].name, sizeof(items[2].name), "Time Zone");
		{
			char zone[128] = {0};
			if (exists(TZ_PATH)) { getFile(TZ_PATH, zone, sizeof(zone)); trimTrailingNewlines(zone); }
			for (char* c=zone; *c; c++) if (*c=='_') *c = ' ';
			snprintf(items[2].desc, sizeof(items[2].desc), "%s", zone[0] ? zone : "System default (UTC)");
		}
		snprintf(items[3].name, sizeof(items[3].name), "Clock Format");
		snprintf(items[3].value, sizeof(items[3].value), "%s", Clock_is24() ? "24 Hours" : "AM/PM");
		snprintf(items[3].desc, sizeof(items[3].desc), "Choose how the clock is shown.");
		snprintf(items[4].name, sizeof(items[4].name), "Navigation sound");
		snprintf(items[4].value, sizeof(items[4].value), "%s", NavSound_isOn() ? "Enable" : "Disable");
		snprintf(items[4].desc, sizeof(items[4].desc), "Play a sound when you move through the menus.");
		snprintf(items[5].name, sizeof(items[5].name), "RetroAchievements");
		{
			RaCfg rc;
			RaCfg_read(&rc);
			snprintf(items[5].desc, sizeof(items[5].desc), "Account and settings for RetroAchievements. %s", (rc.user[0] && rc.token[0]) ? (rc.enabled ? "Currently on." : "Currently off.") : "Not logged in.");
		}

		snprintf(items[6].name, sizeof(items[6].name), "Screenshots");
		snprintf(items[6].value, sizeof(items[6].value), "%s", Shot_isOn() ? "Enable" : "Disable");
		snprintf(items[6].desc, sizeof(items[6].desc), "Press R1 + R2 in any menu to save a screenshot in the Screenshots folder.");

		snprintf(items[7].name, sizeof(items[7].name), "Battery Style");
		snprintf(items[7].value, sizeof(items[7].value), "%s", GFX_batteryPercentOn() ? "Percentage" : "Icon");
		snprintf(items[7].desc, sizeof(items[7].desc), "%s", GFX_batteryPercentOn()
			? "Percentage: the charge as a number inside a ring. Green while charging, red at 20% or lower."
			: "Icon: the classic battery icon with its level bar.");

		snprintf(items[8].name, sizeof(items[8].name), "Transitions");
		snprintf(items[8].value, sizeof(items[8].value), "%s", GFX_transitionOn() ? "Enable" : "Disable");
		snprintf(items[8].desc, sizeof(items[8].desc), "Pixel-grid transition when opening the home, starting a game and going to sleep or waking up.");

		snprintf(items[9].name, sizeof(items[9].name), "Player Hint");
		snprintf(items[9].value, sizeof(items[9].value), "%s", Mu_hintOn() ? "Enable" : "Disable");
		snprintf(items[9].desc, sizeof(items[9].desc), "Shows a hint at the bottom of the home and the menus: pressing L2 + R2 opens the music player.");

		snprintf(items[10].name, sizeof(items[10].name), "Version");
		{
			char ver[64];
			Upd_installed(ver, sizeof(ver));
			snprintf(items[10].value, sizeof(items[10].value), "%s", ver);
			if (Upd_available()) {
				char latest[64] = {0};
				Upd_info("latest", latest, sizeof(latest));
				snprintf(items[10].desc, sizeof(items[10].desc), "Update available: %s. Press A to download and install it.", latest);
			}
			else snprintf(items[10].desc, sizeof(items[10].desc), "Press A to check for updates.");
		}

		opt_title = "MaxUI Options";
		int ev = Opt_run(screen, items, 11, &st, 1);
		opt_title = NULL;
		if (ev==OPT_BACK) break;
		if (st.selected==0) Mode_set((Mode_get() + 1) % 3);
		else if (st.selected==1) {
			if (ev==OPT_CONFIRM) Conn_menu(screen);
		}
		else if (st.selected==2) {
			if (ev==OPT_CONFIRM) TimeZone_menu(screen);
		}
		else if (st.selected==3) Clock_set24(!Clock_is24());
		else if (st.selected==4) NavSound_set(!NavSound_isOn());
		else if (st.selected==5) { if (ev==OPT_CONFIRM) Ra_menu(screen); }
		else if (st.selected==6) Shot_set(!Shot_isOn());
		else if (st.selected==7) { // el archivo existe = mostrar
			GFX_batteryPercentSet(!GFX_batteryPercentOn());
		}
		else if (st.selected==8) GFX_transitionSet(!GFX_transitionOn());
		else if (st.selected==9) Mu_hintSet(!Mu_hintOn());
		else if (ev==OPT_CONFIRM) Upd_menu(screen);
	}
	PWR_enableAutosleep();
	if (Mode_get()!=start_mode) mode_changed = 1;
}

///////////////////////////////////////

#define PICO_MODE_PATH SHARED_USERDATA_PATH "/pico_mode"
#define PG_COLS 4
#define PG_VIS_ROWS 3
#define PG_IMG 128
#define PG_FRAME 4
#define PG_GAP_Y 14
#define PG_NO_RANK 1000000

typedef struct PicoGame {
	char path[256];
	char name[128];
	int rank;
	time_t mtime;
	SDL_Surface* img;
} PicoGame;

#define PICO_SORT_PATH SHARED_USERDATA_PATH "/pico_sort"
#define PICO_SORT_COUNT 3
static char* pico_sort_names[PICO_SORT_COUNT] = { "Recently Played", "Alphabetically", "Recently Downloaded" };
static int pico_sort = 0;

static void Pico_loadSort(void) {
	pico_sort = 0;
	if (!exists(PICO_SORT_PATH)) return;
	char buf[16] = {0};
	getFile(PICO_SORT_PATH, buf, sizeof(buf));
	int v = atoi(buf);
	if (v>=0 && v<PICO_SORT_COUNT) pico_sort = v;
}
static void Pico_saveSort(void) {
	char buf[16];
	sprintf(buf, "%d", pico_sort);
	putFile(PICO_SORT_PATH, buf);
}

static int Pico_isOn(void) { return exists(PICO_MODE_PATH); }
#define HC_MODE_PATH SHARED_USERDATA_PATH "/hc_mode"
static int Hc_isOn(void) { return exists(HC_MODE_PATH); }
// 0 = MinUI, 1 = Pico-8, 2 = RA
static int Mode_get(void) { return Hc_isOn() ? 2 : (Pico_isOn() ? 1 : 0); }
static void Mode_set(int mode) {
	if (mode==1) putFile(PICO_MODE_PATH, "1"); else unlink(PICO_MODE_PATH);
	if (mode==2) putFile(HC_MODE_PATH, "1"); else unlink(HC_MODE_PATH);
}
static void Pico_setOn(int on) {
	if (on) putFile(PICO_MODE_PATH, "1");
	else unlink(PICO_MODE_PATH);
}

///////////////////////////////////////

#define CLOCK_FMT_PATH SHARED_USERDATA_PATH "/clock_format"

static int Clock_is24(void) {
	if (!exists(CLOCK_FMT_PATH)) return 1;
	char buf[16] = {0};
	getFile(CLOCK_FMT_PATH, buf, sizeof(buf));
	return atoi(buf)!=12;
}
static void Clock_set24(int is24) {
	putFile(CLOCK_FMT_PATH, is24 ? "24" : "12");
}

static int Clock_minute(void) {
	time_t t = time(NULL);
	struct tm* tm = localtime(&t);
	return tm ? tm->tm_hour * 60 + tm->tm_min : -1;
}

#define TIME_SYNC_MARK "/tmp/minui_time_sync"
#define TIME_SYNC_SCRIPT "/tmp/minui_time_sync.sh"
static const char* time_sync_body =
"for URL in http://www.gstatic.com/generate_204 http://cp.cloudflare.com/generate_204 http://example.com; do\n"
"  TS=$(curl -sI -m 8 \"$URL\" 2>/dev/null | tr -d '\\r' | awk 'tolower($1)==\"date:\" { split(\"Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec\", m, \" \"); mon=0; for (i=1;i<=12;i++) if (m[i]==$4) mon=i; if (mon) printf \"%04d-%02d-%02d %s\\n\", $5, mon, $3, $6; exit }')\n"
"  case \"$TS\" in 202[5-9]-*|20[3-9]?-*) ;; *) continue ;; esac\n"
"  date -u -s \"$TS\" >/dev/null 2>&1 || continue\n"
"  hwclock -w -u >/dev/null 2>&1\n"
"  date -u '+%F %T' > " SHARED_USERDATA_PATH "/datetime.txt\n"
"  touch " TIME_SYNC_MARK "\n"
"  break\n"
"done\n"
"[ -f " UPD_BIN " ] && sh " UPD_BIN " check\n";

static void Time_maybeSync(void) {
	static unsigned long next_try = 0;
	static int smart_tries = 0;
	unsigned long now = SDL_GetTicks();
	if (now < next_try) return;
	if (!(PLAT_isOnline() & 1)) {
		// Smart Wi-Fi: una sola conexion corta por arranque (hasta 2 intentos) para poner la hora
		if (!Smart_on() || smart_tries>=2 || exists(TIME_SYNC_MARK)) return;
		smart_tries++;
		next_try = now + 60000;
		putFile(TIME_SYNC_SCRIPT, (char*)time_sync_body);
		system("sh -c 'sh " SMART_BIN " up time $$ 20 && /bin/sh " TIME_SYNC_SCRIPT "; sh " SMART_BIN " down time $$' >/dev/null 2>&1 &");
		return;
	}
	next_try = now + 30000;
	struct stat st;
	if (stat(TIME_SYNC_MARK, &st)==0 && time(NULL) - st.st_mtime < 3600) return;
	putFile(TIME_SYNC_SCRIPT, (char*)time_sync_body);
	system("/bin/sh " TIME_SYNC_SCRIPT " >/dev/null 2>&1 &");
}

static void Clock_tick(int* dirty) {
	static int last = -2;
	Net_poll(dirty, 0);
	Time_maybeSync();
	int m = Clock_minute();
	if (m!=last) {
		last = m;
		*dirty = 1;
	}
}

// Iconos de estado a la derecha del reloj. Estan dentro de assets@4x.png, en
// una fila libre bajo los demas graficos: cada icono es de 16x16 unidades
// (64x64 px a 4x) y la fila empieza en y=384 (96 unidades). Posicion 0 (x=0) =
// descarga de RetroAchievements, posicion 1 (x=64) = SSH / File Transfer.
#define STATUS_ICON_Y 96
static SDL_Surface* status_sheet = NULL;
static int status_sheet_tried = 0;
static SDL_Rect status_box[2]; // recuadro real de cada glifo (sin transparencia)
static int status_box_ok[2];

// busca los glifos de la fila de iconos: se ignora la transparencia, asi quedan
// centrados aunque el dibujo no ocupe exactamente la celda de 64x64
static void Status_findGlyphs(SDL_Surface* sh) {
	status_box_ok[0] = status_box_ok[1] = 0;
	if (!sh || sh->format->BytesPerPixel!=4) return;
	int y0 = SCALE1(STATUS_ICON_Y) - SCALE1(8);
	int y1 = SCALE1(STATUS_ICON_Y) + SCALE1(24);
	if (y0<0) y0 = 0;
	if (y1>sh->h) y1 = sh->h;
	int x1 = SCALE1(64);
	if (x1>sh->w) x1 = sh->w;
	int gap_min = SCALE1(2);
	int cluster = 0, in = 0, gap = 0;
	int minx = 0, maxx = 0, miny = 0, maxy = 0;
	SDL_LockSurface(sh);
	for (int x=0; x<=x1 && cluster<2; x++) {
		int has = 0, cy0 = 0, cy1 = 0;
		if (x<x1) {
			for (int y=y0; y<y1; y++) {
				Uint32 px = *(Uint32*)((Uint8*)sh->pixels + y*sh->pitch + x*4);
				Uint8 r, g, b, al;
				SDL_GetRGBA(px, sh->format, &r, &g, &b, &al);
				if (al>16) {
					if (!has) cy0 = y;
					cy1 = y;
					has = 1;
				}
			}
		}
		if (has) {
			if (!in) { in = 1; minx = x; miny = cy0; maxy = cy1; }
			if (cy0<miny) miny = cy0;
			if (cy1>maxy) maxy = cy1;
			maxx = x;
			gap = 0;
		}
		else if (in) {
			gap++;
			if (gap>=gap_min || x>=x1) {
				status_box[cluster] = (SDL_Rect){minx, miny, maxx-minx+1, maxy-miny+1};
				status_box_ok[cluster] = 1;
				cluster++;
				in = 0;
				gap = 0;
			}
		}
	}
	SDL_UnlockSurface(sh);
}

static SDL_Surface* Status_sheet(void) {
	if (!status_sheet_tried) {
		status_sheet_tried = 1;
		char path[MAX_PATH];
		snprintf(path, sizeof(path), RES_PATH "/assets@%ix.png", SCALE1(1));
		status_sheet = IMG_Load(path);
		Status_findGlyphs(status_sheet);
	}
	return status_sheet;
}

// dibuja el icono idx centrado en una celda de 16x16 unidades en (x, y)
static void Status_blit(SDL_Surface* screen, int idx, int x, int y, int size) {
	SDL_Surface* sh = Status_sheet();
	if (!sh || idx<0 || idx>1) return;
	int cell = size;
	SDL_Rect src;
	if (status_box_ok[idx]) src = status_box[idx];
	else {
		src = (SDL_Rect){ idx*cell, SCALE1(STATUS_ICON_Y), cell, cell };
		if (src.x+cell>sh->w || src.y+cell>sh->h) return;
	}
	SDL_BlitSurface(sh, &src, screen, &(SDL_Rect){x + (cell-src.w)/2, y + (cell-src.h)/2});
}

// iconos de colores de la hoja de recursos (fila y=96 unidades, 16x16 cada uno):
// 2 = medalla (completado), 3 = corona (sin uso), 4 = logo de RetroAchievements (modo RA)
static void Sheet_icon(SDL_Surface* screen, int idx, int x, int y) {
	SDL_Surface* sh = Status_sheet();
	if (!sh) return;
	int sz = SCALE1(16);
	SDL_Rect src = { idx*sz, SCALE1(STATUS_ICON_Y), sz, sz };
	if (src.x+sz>sh->w || src.y+sz>sh->h) return;
	SDL_BlitSurface(sh, &src, screen, &(SDL_Rect){x, y});
}

// celda de la hoja recortada a su glifo y centrada (nota musical)
static void Sheet_tight(SDL_Surface* screen, int idx, int x, int y, int size) {
	SDL_Surface* sh = Status_sheet();
	static SDL_Rect box[8]; static int box_ok[8];
	if (!sh || idx<0 || idx>7) return;
	SDL_Rect cell = { idx*size, SCALE1(STATUS_ICON_Y), size, size };
	if (cell.x+size>sh->w || cell.y+size>sh->h) return;
	if (!box_ok[idx]) {
		int minx = size, miny = size, maxx = -1, maxy = -1;
		SDL_Surface* cv = SDL_ConvertSurfaceFormat(sh, SDL_PIXELFORMAT_ARGB8888, 0);
		if (cv) {
			for (int j=0; j<size; j++) for (int i=0; i<size; i++) {
				Uint32 px = ((Uint32*)((Uint8*)cv->pixels + (cell.y+j)*cv->pitch))[cell.x+i];
				if ((px>>24)>40) { if (i<minx) minx = i; if (i>maxx) maxx = i; if (j<miny) miny = j; if (j>maxy) maxy = j; }
			}
			SDL_FreeSurface(cv);
		}
		box[idx] = maxx<0 ? (SDL_Rect){0,0,size,size} : (SDL_Rect){minx, miny, maxx-minx+1, maxy-miny+1};
		box_ok[idx] = 1;
	}
	SDL_Rect src = { cell.x+box[idx].x, cell.y+box[idx].y, box[idx].w, box[idx].h };
	SDL_BlitSurface(sh, &src, screen, &(SDL_Rect){x + (size-src.w)/2, y + (size-src.h)/2});
}

static void Clock_draw(SDL_Surface* screen) {
	time_t t = time(NULL);
	struct tm* tm = localtime(&t);
	if (!tm) return;
	char buf[32];
	if (Clock_is24()) strftime(buf, sizeof(buf), "%H:%M", tm);
	else {
		strftime(buf, sizeof(buf), "%I:%M %p", tm);
		if (buf[0]=='0') memmove(buf, buf+1, strlen(buf));
	}
	SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, buf, COLOR_WHITE);
	if (!text) return;
	int iw = SCALE1(16);
	int gap = SCALE1(6);
	int pad = SCALE1(BUTTON_PADDING);
	// icono de la derecha: SSH / File Transfer
	// priority: update available (download icon) > File Transfer/SSH > music
	int right = Upd_available() ? 0 : ((net_ssh || net_http) ? 1 : (access("/tmp/musicd.playing", F_OK)==0 ? 5 : -1));
	int pw = pad * 2 + iw + gap + text->w;
	if (right>=0) pw += gap + iw;
	int x = (screen->w - pw) / 2;
	int y = SCALE1(5);
	GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){x, y, pw, SCALE1(PILL_SIZE)});
	if (Hc_isOn()) Sheet_icon(screen, 4, x + pad, y + (SCALE1(PILL_SIZE) - iw) / 2);
	else GFX_blitAsset(Pico_isOn() ? ASSET_MODE_PICO : ASSET_MODE_MINUI, NULL, screen, &(SDL_Rect){x + pad, y + (SCALE1(PILL_SIZE) - iw) / 2});
	SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){x + pad + iw + gap, y + SCALE1(4)});
	if (right==5) Sheet_tight(screen, 5, x + pad + iw + gap + text->w + gap, y + (SCALE1(PILL_SIZE) - iw) / 2, iw);
	else if (right>=0) Status_blit(screen, right, x + pad + iw + gap + text->w + gap, y + (SCALE1(PILL_SIZE) - iw) / 2, iw);
	SDL_FreeSurface(text);
}

static void Pico_add(PicoGame** list, int* n, int* cap, const char* path, const char* file, time_t mtime) {
	if (*n>=*cap) {
		*cap = *cap ? *cap * 2 : 64;
		*list = realloc(*list, sizeof(PicoGame) * (*cap));
	}
	PicoGame* g = &(*list)[(*n)++];
	memset(g, 0, sizeof(PicoGame));
	snprintf(g->path, sizeof(g->path), "%s", path);
	char base[256];
	snprintf(base, sizeof(base), "%s", file);
	size_t l = strlen(base);
	if (l>4 && strcasecmp(base+l-4, ".png")==0) base[l-4] = '\0';
	l = strlen(base);
	if (l>3 && strcasecmp(base+l-3, ".p8")==0) base[l-3] = '\0';
	char* nm = base;
	trimSortingMeta(&nm);
	snprintf(g->name, sizeof(g->name), "%s", nm);
	g->rank = PG_NO_RANK;
	g->mtime = mtime;
}

static void Pico_scan(const char* dir, PicoGame** list, int* n, int* cap, int depth) {
	if (depth>8) return;
	DIR* dh = opendir(dir);
	if (!dh) return;
	struct dirent* dp;
	while ((dp = readdir(dh))!=NULL) {
		if (hide(dp->d_name)) continue;
		char full[512];
		snprintf(full, sizeof(full), "%s/%s", dir, dp->d_name);
		if (strlen(full)>=255) continue;
		struct stat st;
		if (stat(full, &st)!=0) continue;
		if (S_ISDIR(st.st_mode)) Pico_scan(full, list, n, cap, depth+1);
		else if (suffixMatch(".p8", dp->d_name) || suffixMatch(".p8.png", dp->d_name)) Pico_add(list, n, cap, full, dp->d_name, st.st_mtime);
	}
	closedir(dh);
}

static int Pico_cmp(const void* a, const void* b) {
	const PicoGame* x = a;
	const PicoGame* y = b;
	if (pico_sort==0 && x->rank!=y->rank) return x->rank - y->rank;
	if (pico_sort==2 && x->mtime!=y->mtime) return x->mtime>y->mtime ? -1 : 1;
	int c = strcasecmp(x->name, y->name);
	if (c) return c;
	return strcmp(x->path, y->path);
}

static int Pico_load(PicoGame** out) {
	PicoGame* list = NULL;
	int n = 0, cap = 0;
	DIR* dh = opendir(ROMS_PATH);
	if (dh) {
		struct dirent* dp;
		while ((dp = readdir(dh))!=NULL) {
			if (hide(dp->d_name)) continue;
			char full[512];
			snprintf(full, sizeof(full), "%s/%s", ROMS_PATH, dp->d_name);
			if (strlen(full)>=255) continue;
			struct stat st;
			if (stat(full, &st)!=0 || !S_ISDIR(st.st_mode)) continue;
			char emu_name[256];
			getEmuName(full, emu_name);
			if (exactMatch(emu_name, SW_TAG_PICO)) Pico_scan(full, &list, &n, &cap, 0);
		}
		closedir(dh);
	}
	if (recents) {
		for (int i=0; i<recents->count; i++) {
			Recent* recent = recents->items[i];
			char sd_path[256];
			snprintf(sd_path, sizeof(sd_path), "%s%s", SDCARD_PATH, recent->path);
			for (int k=0; k<n; k++) {
				if (strcmp(list[k].path, sd_path)==0) {
					if (i<list[k].rank) list[k].rank = i;
					break;
				}
			}
		}
	}
	if (n>1) qsort(list, n, sizeof(PicoGame), Pico_cmp);
	*out = list;
	return n;
}

static void Pico_placeholder(SDL_Surface* out) {
	SDL_FillRect(out, NULL, SDL_MapRGB(out->format, 0x1d, 0x2b, 0x53));
	Uint32 edge = SDL_MapRGB(out->format, 0x83, 0x76, 0x9c);
	SDL_FillRect(out, &(SDL_Rect){0, 0, PG_IMG, 4}, edge);
	SDL_FillRect(out, &(SDL_Rect){0, PG_IMG-4, PG_IMG, 4}, edge);
	SDL_FillRect(out, &(SDL_Rect){0, 0, 4, PG_IMG}, edge);
	SDL_FillRect(out, &(SDL_Rect){PG_IMG-4, 0, 4, PG_IMG}, edge);
	SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, "PICO-8", COLOR_WHITE);
	if (text) {
		SDL_BlitSurface(text, NULL, out, &(SDL_Rect){(PG_IMG - text->w) / 2, (PG_IMG - text->h) / 2});
		SDL_FreeSurface(text);
	}
}

static SDL_Surface* Pico_cover(PicoGame* g) {
	if (g->img) return g->img;
	SDL_Surface* out = SDL_CreateRGBSurfaceWithFormat(0, PG_IMG, PG_IMG, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!out) return NULL;
	int ok = 0;
	if (suffixMatch(".p8.png", g->path)) {
		SDL_Surface* bmp = IMG_Load(g->path);
		if (bmp) {
			if (bmp->w==160 && bmp->h==205) {
				SDL_SetSurfaceBlendMode(bmp, SDL_BLENDMODE_NONE);
				SDL_Rect src = {16, 24, PG_IMG, PG_IMG};
				SDL_BlitSurface(bmp, &src, out, NULL);
				ok = 1;
			}
			SDL_FreeSurface(bmp);
		}
	}
	if (!ok) Pico_placeholder(out);
	g->img = out;
	return out;
}

static void Pico_draw(SDL_Surface* screen, PicoGame* games, int n, int sel, int top_row, int show_setting) {
	GFX_clear(screen);
	int hw_w = GFX_blitHardwareGroup(screen, show_setting);
	Clock_draw(screen);

	if (n>0) {
		int max_width = screen->w - SCALE1(PADDING * 2) - hw_w - SCALE1(BUTTON_MARGIN);
		char display_name[256];
		int text_width = GFX_truncateText(font.large, games[sel].name, display_name, max_width, SCALE1(BUTTON_PADDING*2));
		max_width = MIN(max_width, text_width);
		SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, display_name, COLOR_WHITE);
		GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){SCALE1(PADDING), SCALE1(PADDING), max_width, SCALE1(PILL_SIZE)});
		SDL_BlitSurface(text, &(SDL_Rect){0, 0, max_width-SCALE1(BUTTON_PADDING*2), text->h}, screen, &(SDL_Rect){SCALE1(PADDING+BUTTON_PADDING), SCALE1(PADDING+4)});
		SDL_FreeSurface(text);
	}

	int area_w = screen->w - SCALE1(PADDING * 2);
	int gap_x = (area_w - PG_COLS * PG_IMG) / (PG_COLS - 1);
	int gy = SCALE1(PADDING + PILL_SIZE) + PG_FRAME;
	int grid_h = PG_VIS_ROWS * PG_IMG + (PG_VIS_ROWS - 1) * PG_GAP_Y;
	Uint32 white = SDL_MapRGB(screen->format, 255, 255, 255);

	if (n==0) {
		GFX_blitMessage(font.large, "No Pico-8 games found", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
	}
	for (int j=0; j<PG_VIS_ROWS; j++) {
		for (int c=0; c<PG_COLS; c++) {
			int i = (top_row + j) * PG_COLS + c;
			if (i>=n) break;
			int x = SCALE1(PADDING) + c * (PG_IMG + gap_x);
			int y = gy + j * (PG_IMG + PG_GAP_Y);
			if (i==sel) {
				SDL_Rect f = {x - PG_FRAME, y - PG_FRAME, PG_IMG + PG_FRAME * 2, PG_IMG + PG_FRAME * 2};
				SDL_FillRect(screen, &f, white);
			}
			SDL_Surface* img = Pico_cover(&games[i]);
			if (img) SDL_BlitSurface(img, NULL, screen, &(SDL_Rect){x, y});
		}
	}

	int ax = screen->w - SCALE1(PADDING) + (SCALE1(PADDING) - SCALE1(OPT_SCROLL_WIDTH)) / 2;
	if (top_row>0) GFX_blitAsset(ASSET_SCROLL_UP, NULL, screen, &(SDL_Rect){ax, gy});
	if ((top_row + PG_VIS_ROWS) * PG_COLS < n) GFX_blitAsset(ASSET_SCROLL_DOWN, NULL, screen, &(SDL_Rect){ax, gy + grid_h - SCALE1(OPT_SCROLL_HEIGHT)});

	if (show_setting && !GetHDMI()) GFX_blitHardwareHints(screen, show_setting);
	else GFX_blitButtonGroup((char*[]){
		"L3/R3","MENU",
		NULL }, 0, screen, 0);
	GFX_blitButtonGroup((char*[]){ "START","SPLORE", "A","OPEN", NULL }, 1, screen, 1);
}

static int Mu_hook(SDL_Surface* screen, int* dirty);
static int Mu_hookWake(SDL_Surface* screen, int* dirty);
static void Mu_drawBar(SDL_Surface* s, int sel);
static void Pico_switcher(SDL_Surface* screen, const char* path);
static void Pico_run(SDL_Surface* screen) {
	PicoGame* games = NULL;
	Pico_loadSort();
	int n = Pico_load(&games);
	unsigned long msg_until = 0;
	int sel = 0, top_row = 0;
	int dirty = 1;
	int show_setting = 0;
	int was_online = PLAT_isOnline();
	int rows = (n + PG_COLS - 1) / PG_COLS;
	int page = PG_COLS * PG_VIS_ROWS;

	while (!quit && Pico_isOn()) {
		GFX_startFrame();
		unsigned long now = SDL_GetTicks();
		PAD_poll();

		PWR_update(&dirty, &show_setting, NULL, NULL);
		if (Mu_hook(screen, &dirty)) continue;

		int is_online = PLAT_isOnline();
		if (was_online!=is_online) dirty = 1;
		was_online = is_online;
		Clock_tick(&dirty);

		if (PAD_tappedMenu(now)) {
			Options_open(screen);
			dirty = 1;
			continue;
		}

		if (n>0) {
			int old = sel;
			if (PAD_justRepeated(BTN_LEFT)) sel = (sel + n - 1) % n;
			else if (PAD_justRepeated(BTN_RIGHT)) sel = (sel + 1) % n;
			else if (PAD_justRepeated(BTN_UP)) {
				if (sel - PG_COLS >= 0) sel -= PG_COLS;
				else {
					int last_row_start = (rows - 1) * PG_COLS;
					sel = MIN(n - 1, last_row_start + (sel % PG_COLS));
				}
			}
			else if (PAD_justRepeated(BTN_DOWN)) {
				if (sel + PG_COLS < n) sel += PG_COLS;
				else if (sel / PG_COLS < rows - 1) sel = n - 1;
				else sel = sel % PG_COLS;
			}
			else if (PAD_justRepeated(BTN_L1)) sel = MAX(0, sel - page);
			else if (PAD_justRepeated(BTN_R1)) sel = MIN(n - 1, sel + page);
			if (sel!=old) {
				int row = sel / PG_COLS;
				if (row<top_row) top_row = row;
				else if (row>=top_row + PG_VIS_ROWS) top_row = row - PG_VIS_ROWS + 1;
				dirty = 1;
			}
			if (PAD_justPressed(BTN_A)) {
				Pico_switcher(screen, games[sel].path); // pantalla del switcher solo con este juego: Resume/Open, States y Splore
				dirty = 1;
				continue;
			}
		}

		if (n>1 && PAD_justPressed(BTN_SELECT)) {
			char keep[256];
			snprintf(keep, sizeof(keep), "%s", games[sel].path);
			pico_sort = (pico_sort + 1) % PICO_SORT_COUNT;
			Pico_saveSort();
			qsort(games, n, sizeof(PicoGame), Pico_cmp);
			for (int i=0; i<n; i++) {
				if (strcmp(games[i].path, keep)==0) { sel = i; break; }
			}
			top_row = (sel / PG_COLS) - ((sel / PG_COLS) % PG_VIS_ROWS);
			int last_top = rows - PG_VIS_ROWS;
			if (last_top<0) last_top = 0;
			if (top_row>last_top) top_row = last_top;
			msg_until = SDL_GetTicks() + 1000;
			dirty = 1;
		}

		if (msg_until && SDL_GetTicks()>=msg_until) {
			msg_until = 0;
			dirty = 1;
		}

		if (PAD_justPressed(BTN_START)) {
			char emu_path[256];
			getEmuPath(SW_TAG_PICO, emu_path);
			char cmd[256];
			sprintf(cmd, "'%s' ''", escapeSingleQuotes(emu_path));
			queueNext(cmd);
			continue;
		}

		if (dirty) {
			Pico_draw(screen, games, n, sel, top_row, show_setting);
			if (msg_until) {
				SDL_Surface* text = TTF_RenderUTF8_Blended(font.tiny, pico_sort_names[pico_sort], COLOR_BLACK);
				if (text) {
					int ph = SCALE1(BUTTON_SIZE);
					int pad = SCALE1(10);
					int pw = text->w + pad * 2;
					int px = (screen->w - pw) / 2;
					int py = (screen->h - ph) / 2;
					GFX_blitPill(ASSET_BUTTON, screen, &(SDL_Rect){px, py, pw, ph});
					SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){px + pad, py + (ph - text->h) / 2});
					SDL_FreeSurface(text);
				}
			}
			Mu_drawBar(screen, -1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}

	for (int i=0; i<n; i++) if (games[i].img) SDL_FreeSurface(games[i].img);
	free(games);
}

#define SW_ITEM_COUNT 5
static char* sw_items[SW_ITEM_COUNT] = { "Resume", "States", "Cheats", "Achievements", "Splore" };

static void Switcher_openSplore(Entry* entry) {
	char emu_name[256];
	getEmuName(entry->path, emu_name);
	char emu_path[256];
	getEmuPath(emu_name, emu_path);
	char cmd[256];
	sprintf(cmd, "'%s' ''", escapeSingleQuotes(emu_path));
	queueNext(cmd);
}

static void Switcher_draw(SDL_Surface* screen, int hw_width, Entry* entry, int selected, int count) {
	Switcher_refreshItems(entry);
	// píldora con el nombre (sin cambios)
	char* name = entry->name;
	trimSortingMeta(&name);
	int max_width = screen->w - SCALE1(PADDING * 2) - hw_width;
	char display_name[256];
	int text_width = GFX_truncateText(font.large, name, display_name, max_width, SCALE1(BUTTON_PADDING*2));
	max_width = MIN(max_width, text_width);

	SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, display_name, COLOR_WHITE);
	GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){SCALE1(PADDING), SCALE1(PADDING), max_width, SCALE1(PILL_SIZE)});
	SDL_BlitSurface(text, &(SDL_Rect){0, 0, max_width-SCALE1(BUTTON_PADDING*2), text->h}, screen, &(SDL_Rect){
		SCALE1(PADDING+BUTTON_PADDING),
		SCALE1(PADDING+4)
	});
	SDL_FreeSurface(text);

	// caja a la izquierda
	int hw = screen->w / 2;
	int hh = screen->h / 2;
	int pw = hw + SCALE1(SW_WINDOW_RADIUS*2);
	int ph = hh + SCALE1(SW_WINDOW_RADIUS*2 + SW_PAGINATION_HEIGHT + SW_WINDOW_RADIUS);
	// la columna de opciones es mas ancha por "Achievements": la caja se corre a la izquierda para que quepa con margen parejo
	int opt_w = 0;
	TTF_SizeUTF8(font.large, "Achievements", &opt_w, NULL);
	opt_w += SCALE1(BUTTON_PADDING*2);
	int sw_gap = SCALE1(PADDING/2);
	int sw_margin = (screen->w - pw - sw_gap - opt_w) / 2;
	if (sw_margin > SCALE1(PADDING)) sw_margin = SCALE1(PADDING);
	if (sw_margin < SCALE1(6)) sw_margin = SCALE1(6);
	int ox = sw_margin;
	int oy = (screen->h - ph) / 2;
	int box_right = ox + pw;

	GFX_blitRect(ASSET_STATE_BG, screen, &(SDL_Rect){ox,oy,pw,ph});
	ox += SCALE1(SW_WINDOW_RADIUS);
	oy += SCALE1(SW_WINDOW_RADIUS);

	SDL_Rect box = {ox,oy,hw,hh};
	SDL_FillRect(screen, &box, 0);

	char bmp_path[256];
	int drawn = 0;
	if (sw_saves ? Switcher_slotPath(entry, sw_slot, bmp_path) : Switcher_bmpPath(entry, bmp_path)) {
		SDL_Surface* bmp = IMG_Load(bmp_path);
		if (bmp) {
			SDL_Rect src = {0, 0, bmp->w, bmp->h};
			if (bmp->w==160 && bmp->h==205) src = (SDL_Rect){16, 24, 128, 128}; // cartucho Pico-8: solo la etiqueta
			int dw = hw;
			int dh = src.h * hw / src.w;
			if (dh>hh) {
				dh = hh;
				dw = src.w * hh / src.h;
			}
			SDL_BlitScaled(bmp, &src, screen, &(SDL_Rect){ox+(hw-dw)/2, oy+(hh-dh)/2, dw, dh});
			SDL_FreeSurface(bmp);
			drawn = 1;
		}
	}
	int hover_id = sw_saves ? -1 : sw_ids[sw_option];
	int hover_dim = hover_id==SW_SAVES || hover_id==SW_CHEATS || hover_id==SW_ACH || hover_id==SW_SPLORE;
	if (!drawn && !hover_dim) GFX_blitMessage(font.large, sw_saves ? (Switcher_slotExists(entry, sw_slot) ? "No Preview" : "Empty Slot") : "No Preview", screen, &box);
	if (hover_dim) {
		Switcher_dim(screen, &box);
		char* hover_text = "";
		char ra_text[40] = "Retro\nAchievements";
		if (hover_id==SW_ACH) { // en una linea si cabe; si no, "Retro" y "Achievements" en dos
			int rw = 0;
			TTF_SizeUTF8(font.large, "RetroAchievements", &rw, NULL);
			if (rw <= box.w - SCALE1(16)) snprintf(ra_text, sizeof(ra_text), "RetroAchievements");
			hover_text = ra_text;
		}
		else if (hover_id==SW_SAVES) hover_text = "Save States\nManager";
		else if (hover_id==SW_CHEATS) hover_text = "Cheats\nVault";
		else if (hover_id==SW_SPLORE) hover_text = "Pico-8\nSplore";
		GFX_blitMessage(font.large, hover_text, screen, &box);
	}

	int n = sw_saves ? SW_STATE_COUNT : (count<SW_SLOT_COUNT ? count : SW_SLOT_COUNT);
	int cur = sw_saves ? sw_slot : selected;
	ox += (pw-SCALE1(15*n))/2 - SCALE1(SW_WINDOW_RADIUS);
	oy += hh+SCALE1(SW_WINDOW_RADIUS);
	for (int i=0; i<n; i++) {
		if (i==cur) GFX_blitAsset(ASSET_PAGE, NULL, screen, &(SDL_Rect){ox+SCALE1(i*15),oy});
		else GFX_blitAsset(ASSET_DOT, NULL, screen, &(SDL_Rect){ox+SCALE1(i*15)+4,oy+SCALE1(2)});
	}

	// opciones a la derecha, con la misma fuente que el home
	int gap = SCALE1(PADDING/2);
	int col_x = box_right + gap;
	int col_w = screen->w - SCALE1(PADDING) - col_x;
	int row_h = SCALE1(PILL_SIZE);
	int list_h = row_h * SW_ROWS;
	int list_y = (screen->h - list_h) / 2;

	if (sw_saves && sw_del) {
		int shift = SCALE1(6);
		char* msg = sw_slot==SW_AUTO_INDEX ? "Delete\nautosave and\nstart fresh?" : "Delete this\nstate?";
		GFX_blitMessage(font.large, msg, screen, &(SDL_Rect){col_x + shift, list_y, col_w, list_h});
		return;
	}
	char* names[SW_ROWS];
	int cnt = 0;
	int cur_opt = 0;
	if (sw_saves) {
		names[cnt++] = "Load";
		names[cnt++] = "Delete";
		cur_opt = sw_sopt;
	}
	else {
		for (int i=0; i<sw_count; i++) {
			names[cnt++] = (sw_ids[i]==SW_PLAY && (Switcher_isSplore(entry) || (Switcher_isPico(entry) && !Switcher_p8HasAuto(entry)))) ? "Open" : sw_items[sw_ids[i]];
		}
		cur_opt = sw_option;
	}
	for (int i=0; i<cnt; i++) {
		char* item = names[i];
		SDL_Color color = COLOR_WHITE;
		int y = list_y + i*row_h;
		int w = 0;
		TTF_SizeUTF8(font.large, item, &w, NULL);
		if (i==cur_opt) {
			GFX_blitPill(ASSET_WHITE_PILL, screen, &(SDL_Rect){col_x, y, w + SCALE1(BUTTON_PADDING*2), row_h});
			color = COLOR_BLACK;
		}
		SDL_Surface* label = TTF_RenderUTF8_Blended(font.large, item, color);
		SDL_BlitSurface(label, NULL, screen, &(SDL_Rect){col_x + SCALE1(BUTTON_PADDING), y + (row_h - label->h)/2});
		SDL_FreeSurface(label);
	}
	if (sw_saves) {
		char msg[32];
		if (sw_slot==SW_AUTO_INDEX) strcpy(msg, "Autosave");
		else sprintf(msg, "Slot %d", sw_slot+1);
		GFX_blitMessage(font.large, msg, screen, &(SDL_Rect){col_x, list_y + cnt*row_h + SCALE1(8), col_w, row_h});
	}
}

///////////////////////////////////////
// Modo Pico-8 (cuadricula): A sobre un juego abre la pantalla del switcher solo con ese juego
// (captura del autoguardado + Resume, States y Splore; sin autoguardado: caratula + Open, States y Splore). B vuelve a la cuadricula.
///////////////////////////////////////

static void Pico_switcher(SDL_Surface* screen, const char* path) {
	char p[256];
	snprintf(p, sizeof(p), "%s", path);
	Entry* cur = Entry_new(p, ENTRY_ROM);
	sw_option = 0; sw_confirm = 0; sw_saves = 0; sw_del = 0; sw_sopt = 0; sw_slot = 0;
	int dirty = 1;
	int show_setting = 0;
	while (!quit && Pico_isOn()) {
		GFX_startFrame();
		unsigned long now = SDL_GetTicks();
		PAD_poll();
		PWR_update(&dirty, &show_setting, NULL, NULL);
		if (Mu_hook(screen, &dirty)) continue;
		Clock_tick(&dirty);

		if (PAD_tappedMenu(now)) {
			Options_open(screen);
			dirty = 1;
			continue;
		}

		Switcher_refreshItems(cur);
		if (sw_saves) {
			if (sw_del) {
				if (PAD_justPressed(BTN_A)) {
					dirty = 1;
					if (sw_slot==SW_AUTO_INDEX) { Switcher_startFresh(cur); continue; }
					Switcher_deleteState(cur, sw_slot);
					sw_del = 0;
				}
				else if (PAD_justPressed(BTN_B)) { sw_del = 0; dirty = 1; }
			}
			else if (PAD_justPressed(BTN_LEFT)) { sw_slot = (sw_slot + SW_STATE_COUNT - 1) % SW_STATE_COUNT; dirty = 1; }
			else if (PAD_justPressed(BTN_RIGHT)) { sw_slot = (sw_slot + 1) % SW_STATE_COUNT; dirty = 1; }
			else if (PAD_justRepeated(BTN_UP) || PAD_justRepeated(BTN_DOWN)) { sw_sopt = !sw_sopt; dirty = 1; }
			else if (PAD_justPressed(BTN_B)) { sw_saves = 0; dirty = 1; }
			else if (PAD_justPressed(BTN_A)) {
				dirty = 1;
				if (Switcher_slotExists(cur, sw_slot)) {
					if (sw_sopt==0) {
						sw_force_slot = Switcher_slotNum(cur, sw_slot);
						Entry_open(cur);
						sw_force_slot = -1;
						continue;
					}
					else sw_del = 1;
				}
			}
		}
		else {
			if (PAD_justRepeated(BTN_UP)) { sw_option = (sw_option + sw_count - 1) % sw_count; dirty = 1; }
			else if (PAD_justRepeated(BTN_DOWN)) { sw_option = (sw_option + 1) % sw_count; dirty = 1; }
			else if (PAD_justPressed(BTN_B)) break;
			else if (PAD_justPressed(BTN_A)) {
				int action = sw_ids[sw_option];
				dirty = 1;
				if (action==SW_PLAY) { Entry_open(cur); continue; } // sin should_resume: carga el autoguardado si lo hay
				else if (action==SW_SAVES) { sw_saves = 1; sw_slot = 0; sw_sopt = 0; sw_del = 0; }
				else if (action==SW_SPLORE) { Switcher_openSplore(cur); continue; }
			}
		}

		if (dirty) {
			GFX_clear(screen);
			int ow = GFX_blitHardwareGroup(screen, show_setting);
			Clock_draw(screen);
			Switcher_draw(screen, ow, cur, 0, 1);
			char* a_label = (sw_saves || sw_ids[sw_option]==SW_PLAY) ? "OKAY" : "OPEN";
			if (show_setting && !GetHDMI()) GFX_blitHardwareHints(screen, show_setting);
			else GFX_blitButtonGroup((char*[]){ "L3/R3","MENU", NULL }, 0, screen, 0);
			GFX_blitButtonGroup((char*[]){ "B","BACK", "A",a_label, NULL }, 1, screen, 1);
			Mu_drawBar(screen, -1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	sw_option = 0; sw_saves = 0; sw_del = 0; sw_sopt = 0;
	Entry_free(cur);
}

///////////////////////////////////////

static int hc_systems = 0; // modo Hardcore: 1 = mostrando la lista de sistemas

static void Mode_goList(void) {
	mode_changed = 0;
	hc_systems = 0;
	while (stack->count>1) closeDirectory();
	// la raiz cambia con el modo (en Hardcore no lleva "Recently Played"): se reconstruye
	DirectoryArray_pop(stack);
	top = NULL;
	openDirectory(SDCARD_PATH, 0);
	sw_option = 0; sw_confirm = 0; sw_saves = 0; sw_del = 0; sw_sopt = 0;
}

///////////////////////////////////////
// Modo Hardcore: inicio con el perfil de RetroAchievements.
// Los datos los descarga raprofile.elf (en segundo plano) y quedan en ra/home/.
///////////////////////////////////////

#define HC_DIR RA_DIR_PATH "/home"
#define HC_PROFILE HC_DIR "/profile.txt"
#define HC_REFRESH_SEC 300
#define HC_GAMES 6
#define HC_AVATAR 64
#define HC_CELL 48

typedef struct HcProfile {
	int has;
	char user[64];
	long points, truepoints, softpoints, rank, total;
	long mastered, completed, beaten;
	time_t mtime;
	SDL_Surface* avatar;
	SDL_Surface* games[HC_GAMES];
	// ultimo juego con logros jugado
	int lg_has, lg_pct, lg_award; // lg_award: 0 nada, 1 beaten, 2 completed
	char lg_title[128];
	SDL_Surface* last;
} HcProfile;
static HcProfile hc;
static int hc_sel = 0;

static SDL_Surface* Hc_scaled(const char* path, int w, int h) {
	SDL_Surface* src = IMG_Load(path);
	if (!src) return NULL;
	SDL_Surface* dst = SDL_CreateRGBSurface(0, w, h, 32, 0x00ff0000,0x0000ff00,0x000000ff,0xff000000);
	if (dst) {
		SDL_FillRect(dst, NULL, SDL_MapRGBA(dst->format, 0,0,0,255));
		SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_BLEND);
		SDL_BlitScaled(src, NULL, dst, NULL);
	}
	SDL_FreeSurface(src);
	return dst;
}

static void Hc_free(void) {
	if (hc.avatar) SDL_FreeSurface(hc.avatar);
	if (hc.last) SDL_FreeSurface(hc.last);
	for (int i=0; i<HC_GAMES; i++) if (hc.games[i]) SDL_FreeSurface(hc.games[i]);
	memset(&hc, 0, sizeof(hc));
}

// vuelve a leer el cache si cambio; devuelve 1 si hay datos nuevos
static int Hc_load(void) {
	struct stat sb;
	if (stat(HC_PROFILE, &sb)!=0) {
		if (hc.has) { Hc_free(); return 1; }
		return 0;
	}
	if (hc.has && sb.st_mtime==hc.mtime) return 0;
	Hc_free();
	FILE* f = fopen(HC_PROFILE, "r");
	if (!f) return 0;
	char line[200];
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		char* eq = strchr(line, '=');
		if (!eq) continue;
		*eq++ = '\0';
		if (!strcmp(line, "user")) snprintf(hc.user, sizeof(hc.user), "%s", eq);
		else if (!strcmp(line, "points")) hc.points = atol(eq);
		else if (!strcmp(line, "truepoints")) hc.truepoints = atol(eq);
		else if (!strcmp(line, "softpoints")) hc.softpoints = atol(eq);
		else if (!strcmp(line, "rank")) hc.rank = atol(eq);
		else if (!strcmp(line, "total")) hc.total = atol(eq);
		else if (!strcmp(line, "mastered")) hc.mastered = atol(eq);
		else if (!strcmp(line, "completed")) hc.completed = atol(eq);
		else if (!strcmp(line, "beaten")) hc.beaten = atol(eq);
		else if (!strcmp(line, "lg_title")) { snprintf(hc.lg_title, sizeof(hc.lg_title), "%s", eq); hc.lg_has = 1; }
		else if (!strcmp(line, "lg_pct")) hc.lg_pct = atoi(eq);
		else if (!strcmp(line, "lg_award")) hc.lg_award = strstr(eq, "complet") || strstr(eq, "master") ? 2 : (strstr(eq, "beaten") ? 1 : 0);
	}
	fclose(f);
	hc.avatar = Hc_scaled(HC_DIR "/avatar.png", SCALE1(HC_AVATAR), SCALE1(HC_AVATAR));
	if (hc.lg_has) hc.last = Hc_scaled(HC_DIR "/last.png", SCALE1(HC_CELL), SCALE1(HC_CELL));
	for (int i=0; i<HC_GAMES; i++) {
		char p[320];
		snprintf(p, sizeof(p), HC_DIR "/g%d.png", i);
		hc.games[i] = Hc_scaled(p, SCALE1(HC_CELL), SCALE1(HC_CELL));
	}
	hc.mtime = sb.st_mtime;
	hc.has = 1;
	return 1;
}

// 496064 -> "496,064"
static void Hc_fmt(long v, char* out, size_t cap) {
	char raw[32];
	snprintf(raw, sizeof(raw), "%ld", v);
	size_t n = strlen(raw), o = 0;
	for (size_t i=0; i<n && o+2<cap; i++) {
		if (i>0 && (n-i)%3==0) out[o++] = ',';
		out[o++] = raw[i];
	}
	out[o] = '\0';
}

// lanza raprofile.elf en segundo plano si hace falta actualizar (con Wi-Fi y clave configurada)
#define RA_PLAYED_MARK "/tmp/minui_ra_played"
static int hc_force_once = 1; // al abrir MinUI (p. ej. al salir de un juego) se actualiza sin esperar
static void Hc_refresh(void) {
	static time_t last_try = 0;
	time_t now = time(NULL);
	if (last_try && now-last_try<60) return;
	// con Smart Wi-Fi, raprofile enciende el Wi-Fi por su cuenta y lo suelta al terminar
	struct stat sb;
	int smart = Smart_on();
	// con Smart Wi-Fi solo se actualiza si se jugo un juego de minarch con RetroAchievements (minarch deja la marca);
	// Pico-8, Nintendo DS y demas no cambian el perfil, asi que no se enciende el Wi-Fi por ellos
	int played = exists(RA_PLAYED_MARK);
	if (!(PLAT_isOnline() & 1)) {
		if (!smart) return;
		int no_profile = stat(HC_PROFILE, &sb)!=0;
		if (!played && !(no_profile && hc_force_once)) return;
	}
	RaCfg c;
	RaCfg_read(&c);
	if (!c.user[0] || !c.apikey[0]) return;
	int force = smart ? played : hc_force_once;
	if (!force && stat(HC_PROFILE, &sb)==0 && now-sb.st_mtime<HC_REFRESH_SEC) return;
	if (Pid_alive("/tmp/raprofile.pid", "raprofile.elf")) return;
	if (!exists(SYSTEM_PATH "/bin/raprofile.elf")) return;
	last_try = now;
	hc_force_once = 0;
	unlink(RA_PLAYED_MARK);
	pid_t pid = fork();
	if (pid==0) {
		setsid();
		if (fork()!=0) _exit(0);
		int fd = open("/dev/null", O_RDWR);
		if (fd>=0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
		execl(SYSTEM_PATH "/bin/raprofile.elf", "raprofile.elf", RA_DIR_PATH, (char*)NULL);
		_exit(1);
	}
	if (pid>0) waitpid(pid, NULL, 0);
}

static void Hc_text(SDL_Surface* screen, TTF_Font* fnt, const char* text, int x, int y, int max_w, SDL_Color color) {
	char shown[128];
	GFX_truncateText(fnt, text, shown, max_w, 0);
	SDL_Surface* t = TTF_RenderUTF8_Blended(fnt, shown, color);
	if (!t) return;
	SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){x, y});
	SDL_FreeSurface(t);
}

static void Hc_draw(SDL_Surface* screen, int sel, int has_recent, int show_setting) {
	GFX_clear(screen);
	int ow = GFX_blitHardwareGroup(screen, show_setting);
	Clock_draw(screen);

	// lista de dos opciones: igual que la lista normal
	char* labels[2];
	int n = 0;
	if (has_recent) labels[n++] = "Recently Played";
	labels[n++] = "Systems";
	for (int j=0; j<n; j++) {
		int available_width = screen->w - SCALE1(PADDING * 2);
		if (j==0) available_width -= ow;
		char display_name[256];
		SDL_Color text_color = COLOR_WHITE;
		int text_width = GFX_truncateText(font.large, labels[j], display_name, available_width, SCALE1(BUTTON_PADDING*2));
		int max_width = MIN(available_width, text_width);
		if (j==sel) {
			GFX_blitPill(ASSET_WHITE_PILL, screen, &(SDL_Rect){SCALE1(PADDING), SCALE1(PADDING+(j*PILL_SIZE)), max_width, SCALE1(PILL_SIZE)});
			text_color = COLOR_BLACK;
		}
		SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, display_name, text_color);
		SDL_BlitSurface(text, &(SDL_Rect){0, 0, max_width-SCALE1(BUTTON_PADDING*2), text->h}, screen, &(SDL_Rect){SCALE1(PADDING+BUTTON_PADDING), SCALE1(PADDING+(j*PILL_SIZE)+4)});
		SDL_FreeSurface(text);
	}

	int col_x = SCALE1(236);
	int col_w = screen->w - col_x - SCALE1(PADDING);
	if (hc.has) {
		// juego reciente (arriba) y cuadro de 3x2 con los juegos completados mas recientes (abajo)
		int gx = SCALE1(38), fr = SCALE1(3);
		int gy = SCALE1(168);
		int side = SCALE1(HC_CELL) * 3;
		int box_r = gx + side + fr; // borde derecho del cuadro: limite de la fila del juego reciente
		SDL_FillRect(screen, &(SDL_Rect){gx - fr, gy - fr, side + fr*2, SCALE1(HC_CELL)*2 + fr*2}, SDL_MapRGB(screen->format, 255,255,255));
		SDL_FillRect(screen, &(SDL_Rect){gx, gy, side, SCALE1(HC_CELL)*2}, 0);
		for (int i=0; i<HC_GAMES; i++) {
			if (!hc.games[i]) continue;
			SDL_BlitSurface(hc.games[i], NULL, screen, &(SDL_Rect){gx + (i%3)*SCALE1(HC_CELL), gy + (i/3)*SCALE1(HC_CELL)});
		}
		if (hc.lg_has) {
			int ry = SCALE1(106);
			int tx = gx + SCALE1(HC_CELL) + SCALE1(4);
			int icon_x = box_r - SCALE1(16) + SCALE1(3);
			int bar_r = icon_x - SCALE1(1);
			int bar_w = bar_r - tx;
			if (hc.last) SDL_BlitSurface(hc.last, NULL, screen, &(SDL_Rect){gx, ry});
			else SDL_FillRect(screen, &(SDL_Rect){gx, ry, SCALE1(HC_CELL), SCALE1(HC_CELL)}, SDL_MapRGB(screen->format, 40,40,40));
			// nombre
			Hc_text(screen, font.small, hc.lg_title, tx, ry, box_r - tx, COLOR_WHITE);
			// barra de progreso
			int bh = SCALE1(3), by = ry + SCALE1(26);
			int fill = bar_w * hc.lg_pct / 100;
			if (fill > 0) SDL_FillRect(screen, &(SDL_Rect){tx, by, fill, bh}, SDL_MapRGB(screen->format, 255,255,255));
			if (hc.lg_award==1) Sheet_icon(screen, 3, icon_x, by + bh/2 - SCALE1(8));
			else if (hc.lg_award==2) Sheet_icon(screen, 2, icon_x, by + bh/2 - SCALE1(8));
			// porcentaje centrado respecto a la barra completa
			char pc[16];
			int pw = 0;
			snprintf(pc, sizeof(pc), "%d%%", hc.lg_pct);
			TTF_SizeUTF8(font.small, pc, &pw, NULL);
			Hc_text(screen, font.small, pc, tx + (bar_w - pw)/2, ry + SCALE1(34), bar_w, COLOR_DARK_TEXT);
		}

		// perfil a la derecha: tres lineas "etiqueta (gris): valor"; foto y nombre se centran sobre ese bloque
		char pv[48], bv[32], cv[32];
		Hc_fmt(hc.softpoints, pv, sizeof(pv));
		snprintf(bv, sizeof(bv), "%ld", hc.beaten);
		snprintf(cv, sizeof(cv), "%ld", hc.completed);
		int isz = SCALE1(16), gap = SCALE1(6);
		int lw[3] = {0,0,0}, vw[3] = {0,0,0}, tmp = 0;
		TTF_SizeUTF8(font.small, "Points:", &lw[0], NULL);
		TTF_SizeUTF8(font.small, "Beaten:", &lw[1], NULL);
		TTF_SizeUTF8(font.small, "Completed:", &lw[2], NULL);
		TTF_SizeUTF8(font.small, pv, &vw[0], NULL);
		TTF_SizeUTF8(font.small, bv, &vw[1], NULL);
		TTF_SizeUTF8(font.small, cv, &vw[2], NULL);
		vw[1] += isz; vw[2] += isz; // icono antes del numero
		int bw = 0;
		for (int k=0; k<3; k++) { int w = lw[k] + gap + vw[k]; if (w>bw) bw = w; }
		if (bw>col_w) bw = col_w;
		int cx = col_x + bw/2; // centro del bloque de texto
		if (hc.avatar) SDL_BlitSurface(hc.avatar, NULL, screen, &(SDL_Rect){cx - hc.avatar->w/2, SCALE1(111)});
		{ // nombre centrado bajo la foto
			char shown[128];
			GFX_truncateText(font.small, hc.user, shown, col_w, 0);
			TTF_SizeUTF8(font.small, shown, &tmp, NULL);
			Hc_text(screen, font.small, shown, cx - tmp/2, SCALE1(184), col_w, COLOR_WHITE);
		}
		int ly = SCALE1(203), step = SCALE1(24);
		int iy = (TTF_FontHeight(font.small) - SCALE1(16)) / 2; // centra el icono con el texto de la linea
		Hc_text(screen, font.small, "Points:", col_x, ly, col_w, COLOR_DARK_TEXT);
		Hc_text(screen, font.small, pv, col_x + lw[0] + gap, ly, col_w, COLOR_WHITE);
		Hc_text(screen, font.small, "Beaten:", col_x, ly + step, col_w, COLOR_DARK_TEXT);
		Sheet_icon(screen, 3, col_x + lw[1] + gap, ly + step + iy);
		Hc_text(screen, font.small, bv, col_x + lw[1] + gap + isz, ly + step, col_w, COLOR_WHITE);
		Hc_text(screen, font.small, "Completed:", col_x, ly + step*2, col_w, COLOR_DARK_TEXT);
		Sheet_icon(screen, 2, col_x + lw[2] + gap, ly + step*2 + iy);
		Hc_text(screen, font.small, cv, col_x + lw[2] + gap + isz, ly + step*2, col_w, COLOR_WHITE);
	}
	else {
		RaCfg c;
		RaCfg_read(&c);
		char st[16] = {0};
		if (exists("/tmp/raprofile.status")) { getFile("/tmp/raprofile.status", st, sizeof(st)); trimTrailingNewlines(st); }
		const char* msg = "Loading profile...";
		if (!c.user[0] || !c.token[0]) msg = "Log in to\nRetroAchievements\nin MaxUI Options.";
		else if (!c.apikey[0] || !strcmp(st, "nokey")) msg = "Add your API key in the\nFile Transfer web page\n(RetroAchievements).";
		else if (!strcmp(st, "badkey")) msg = "The saved API key is\nnot valid. Update it in\nthe File Transfer page.";
		else if (!strcmp(st, "neterr") && Smart_on() && !(PLAT_isOnline() & 1)) msg = "Could not connect\nto Wi-Fi.";
		else if (!(PLAT_isOnline() & 1) && !Smart_on()) msg = "Connect to Wi-Fi to\nload your profile.";
		GFX_blitMessage(font.small, (char*)msg, screen, &(SDL_Rect){SCALE1(30), SCALE1(100), screen->w - SCALE1(60), SCALE1(160)});
	}

	if (show_setting && !GetHDMI()) GFX_blitHardwareHints(screen, show_setting);
	else GFX_blitButtonGroup((char*[]){
		"L3/R3","MENU",
		NULL }, 0, screen, 0);
	GFX_blitButtonGroup((char*[]){ "A","OPEN", NULL }, 0, screen, 1);
}

// devuelve 1 = Recently Played, 2 = Systems, 0 = salir (modo cambiado o apagado)
static int Hc_run(SDL_Surface* screen) {
	int dirty = 1;
	int show_setting = 0;
	int was_online = PLAT_isOnline();
	unsigned long next_check = 0;
	int has_recent = hasRecents();
	int result = 0;
	Hc_load();
	Hc_refresh();

	while (!quit && Hc_isOn()) {
		GFX_startFrame();
		unsigned long now = SDL_GetTicks();
		PAD_poll();

		PWR_update(&dirty, &show_setting, NULL, NULL);
		if (Mu_hook(screen, &dirty)) continue;

		int is_online = PLAT_isOnline();
		if (was_online!=is_online) { dirty = 1; Hc_refresh(); }
		was_online = is_online;
		Clock_tick(&dirty);

		if (PAD_tappedMenu(now)) {
			Options_open(screen);
			if (mode_changed) break;
			dirty = 1;
			continue;
		}

		int n = has_recent ? 2 : 1;
		if (hc_sel>=n) hc_sel = n-1;
		if (n>1 && (PAD_justRepeated(BTN_UP) || PAD_justRepeated(BTN_DOWN))) {
			hc_sel = (hc_sel + 1) % n;
			dirty = 1;
		}
		if (PAD_justPressed(BTN_A)) {
			result = (has_recent && hc_sel==0) ? 1 : 2;
			Nav_click();
			break;
		}

		if (now>=next_check) {
			next_check = now + 2000;
			if (!hc.has) Hc_refresh(); // p. ej. la clave se acaba de guardar desde File Transfer
			if (Hc_load()) dirty = 1;
			else if (!hc.has) dirty = 1; // el mensaje de estado puede cambiar
		}

		if (dirty) {
			Hc_draw(screen, hc_sel, has_recent, show_setting);
			Mu_drawBar(screen, -1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	return result;
}

///////////////////////////////////////
// Lista de logros del Game Switcher.
// minarch escribe ra/lists/<hash de la ruta>.txt al abrir el juego y al desbloquear un logro;
// si no existe y hay Wi-Fi, "minarch.elf --ra-fetch" la descarga sin abrir el juego.
///////////////////////////////////////

#define ACH_LIST_DIR RA_DIR_PATH "/lists"
#define ACH_BADGE_DIR RA_DIR_PATH "/badges"
#define ACH_MAX 512
#define ACH_BADGE_URL "https://media.retroachievements.org/Badge"

typedef struct AchItem {
	unsigned id, points;
	int unlocked;
	long when;
	char badge[64];
	char title[128];
	char desc[256];
} AchItem;

typedef struct AchList {
	char title[128];
	int total, unlocked, n;
	AchItem* items;
} AchList;

static void Ach_listPath(const char* rom_path, char* out, size_t cap) {
	uint64_t h = 1469598103934665603ULL;
	const unsigned char* p = (const unsigned char*)rom_path;
	while (*p) { h ^= *p++; h *= 1099511628211ULL; }
	snprintf(out, cap, ACH_LIST_DIR "/%016llx.txt", (unsigned long long)h);
}

static int Ach_load(const char* path, AchList* l) {
	memset(l, 0, sizeof(*l));
	FILE* f = fopen(path, "r");
	if (!f) return 0;
	l->items = calloc(ACH_MAX, sizeof(AchItem));
	if (!l->items) { fclose(f); return 0; }
	char line[700];
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		if (!strncmp(line, "title=", 6)) snprintf(l->title, sizeof(l->title), "%s", line + 6);
		else if (!strncmp(line, "total=", 6)) l->total = atoi(line + 6);
		else if (!strncmp(line, "unlocked=", 9)) l->unlocked = atoi(line + 9);
		else if (!strncmp(line, "a=", 2) && l->n < ACH_MAX) {
			AchItem* a = &l->items[l->n];
			char* f1 = line + 2;
			char* fld[7] = {0};
			int k = 0;
			fld[k++] = f1;
			for (char* p = f1; *p && k < 7; p++) if (*p == '|') { *p = '\0'; fld[k++] = p + 1; }
			if (k < 7) continue;
			a->id = (unsigned)strtoul(fld[0], NULL, 10);
			a->points = (unsigned)strtoul(fld[1], NULL, 10);
			a->unlocked = atoi(fld[2]);
			a->when = atol(fld[3]);
			snprintf(a->badge, sizeof(a->badge), "%s", fld[4]);
			snprintf(a->title, sizeof(a->title), "%s", fld[5]);
			snprintf(a->desc, sizeof(a->desc), "%s", fld[6]);
			l->n++;
		}
	}
	fclose(f);
	return 1;
}

static void Ach_badgePath(const AchItem* a, char* out, size_t cap) {
	snprintf(out, cap, ACH_BADGE_DIR "/%s%s.png", a->badge, a->unlocked ? "" : "_lock");
}

// to show: the image of the state, or (an unlocked one whose own image has not come yet) the locked one, so that nothing has to be downloaded just for that
static void Ach_badgeShowPath(const AchItem* a, char* out, size_t cap) {
	Ach_badgePath(a, out, cap);
	if (a->unlocked && !exists(out)) {
		char lk[220];
		snprintf(lk, sizeof(lk), ACH_BADGE_DIR "/%s_lock.png", a->badge);
		if (exists(lk)) snprintf(out, cap, "%s", lk);
	}
}

static SDL_Surface* Ach_badgeSurf(const char* path, int size, int radius) {
	SDL_Surface* src = IMG_Load(path);
	if (!src) return NULL;
	SDL_Surface* dst = SDL_CreateRGBSurface(0, size, size, 32, 0x00ff0000,0x0000ff00,0x000000ff,0xff000000);
	if (!dst) { SDL_FreeSurface(src); return NULL; }
	SDL_FillRect(dst, NULL, 0);
	SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_NONE);
	SDL_BlitScaled(src, NULL, dst, NULL);
	SDL_FreeSurface(src);
	if (radius > 0) {
		uint32_t* px = (uint32_t*)dst->pixels;
		int pitch = dst->pitch / 4;
		for (int y=0; y<radius; y++) {
			for (int x=0; x<radius; x++) {
				float dx = radius - x - 0.5f;
				float dy = radius - y - 0.5f;
				if (dx*dx + dy*dy > (float)radius*radius) {
					px[y*pitch + x] = 0;
					px[y*pitch + (size-1-x)] = 0;
					px[(size-1-y)*pitch + x] = 0;
					px[(size-1-y)*pitch + (size-1-x)] = 0;
				}
			}
		}
	}
	return dst;
}

static pid_t Ach_spawnFetch(const char* rom) {
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
		char emu[256];
		getEmuName((char*)rom, emu);
		if (exactMatch(emu, SW_TAG_GBADS)) { // GBADS trae su propio gba-ds con --ra-fetch
			char exe[512];
			sprintf(exe, "%s/Emus/%s.pak/gba-ds", PAKS_PATH, emu);
			if (!exists(exe)) sprintf(exe, "%s/Emus/%s/%s.pak/gba-ds", SDCARD_PATH, PLATFORM, emu);
			execl(exe, "gba-ds", "--ra-fetch", rom, (char*)NULL);
		}
		else execl(SYSTEM_PATH "/bin/minarch.elf", "minarch.elf", "--ra-fetch", rom, (char*)NULL);
		_exit(1);
	}
	return pid;
}

// baja en segundo plano las badges que faltan (hasta 40), empezando por la fila `from`
static pid_t Ach_spawnBadges(AchList* l, int from, int* missing) {
	char* cmd = malloc(40 * 330 + 64);
	if (!cmd) return 0;
	size_t pos = 0;
	int queued = 0, miss = 0;
	cmd[0] = '\0';
	for (int k=0; k<l->n; k++) {
		AchItem* a = &l->items[(from + k) % l->n];
		char p[220];
		if (!a->badge[0]) continue;
		Ach_badgePath(a, p, sizeof(p));
		if (exists(p)) continue;
		miss++;
		if (queued >= 40) continue;
		pos += (size_t)sprintf(cmd + pos, "nice -n 10 curl -s -f --connect-timeout 5 --max-time 20 -o '%s.tmp' '%s/%s%s.png' && mv '%s.tmp' '%s'; ",
			p, ACH_BADGE_URL, a->badge, a->unlocked ? "" : "_lock", p, p);
		queued++;
	}
	if (missing) *missing = miss;
	pid_t pid = 0;
	if (queued) {
		pid = fork();
		if (pid == 0) {
			setsid();
			int fd = open("/dev/null", O_RDWR);
			if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
			execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
			_exit(1);
		}
		if (pid < 0) pid = 0;
	}
	free(cmd);
	return pid;
}

static void Ach_detail(SDL_Surface* screen, AchItem* a) {
	int text_w = screen->w * 88 / 100;
	char title[160], desc[300], info[96];
	snprintf(title, sizeof(title), "%s", a->title);
	snprintf(desc, sizeof(desc), "%s", a->desc);
	GFX_wrapText(font.medium, title, text_w, 6);
	GFX_wrapText(font.small, desc, text_w, 14);

	if (a->unlocked && a->when > 0) {
		char date[48] = "";
		time_t t = (time_t)a->when;
		struct tm* tm = localtime(&t);
		if (tm) strftime(date, sizeof(date), "%d %b %Y", tm);
		snprintf(info, sizeof(info), "%u points  -  Unlocked %s", a->points, date);
	}
	else snprintf(info, sizeof(info), "%u points  -  %s", a->points, a->unlocked ? "Unlocked" : "Locked");

	int gap = SCALE1(10);
	int tw, th, dw, dh, iw, ih;
	GFX_sizeText(font.medium, title, SCALE1(18), &tw, &th);
	GFX_sizeText(font.small, desc, SCALE1(14), &dw, &dh);
	GFX_sizeText(font.tiny, info, SCALE1(12), &iw, &ih);
	int big = SCALE1(96);
	int room = screen->h - SCALE1(PADDING) * 2 - (th + dh + ih + gap * 3);
	if (room < big) big = MAX(SCALE1(40), room);
	char bp[220];
	Ach_badgeShowPath(a, bp, sizeof(bp));
	SDL_Surface* badge = Ach_badgeSurf(bp, big, SCALE1(10));
	int total = big + gap + th + gap + dh + gap + ih;
	int y = (screen->h - total) / 2;
	if (y < SCALE1(PADDING)) y = SCALE1(PADDING);

	int dirty = 1;
	while (!quit) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_A) || PAD_justPressed(BTN_B)) break;
		PWR_update(&dirty, NULL, NULL, NULL);
		if (Mu_hookWake(screen, &dirty)) continue;
		if (dirty) {
			GFX_clear(screen);
			int cy = y;
			if (badge) SDL_BlitSurface(badge, NULL, screen, &(SDL_Rect){(screen->w - big) / 2, cy});
			cy += big + gap;
			GFX_blitText(font.medium, title, SCALE1(18), COLOR_WHITE, screen, &(SDL_Rect){(screen->w - tw) / 2, cy, tw, th});
			cy += th + gap;
			GFX_blitText(font.small, desc, SCALE1(14), COLOR_LIGHT_TEXT, screen, &(SDL_Rect){(screen->w - dw) / 2, cy, dw, dh});
			cy += dh + gap;
			GFX_blitText(font.tiny, info, SCALE1(12), COLOR_GRAY, screen, &(SDL_Rect){(screen->w - iw) / 2, cy, iw, ih});
			GFX_blitButtonGroup((char*[]){ "B","BACK", NULL }, 0, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	if (badge) SDL_FreeSurface(badge);
}

static int ach_lease = 0;
static void Ach_release(void) { if (ach_lease) { ach_lease = 0; Smart_release("ach"); } }
static void Ach_downloadAll(SDL_Surface* screen, AchList* l);

// la lista guardada puede ser de otra tarjeta SD: pasados 7 dias, con Wi-Fi se vuelve a pedir al abrir Achievements
static int Ach_listStale(const char* path) {
	struct stat sb;
	return stat(path, &sb)==0 && time(NULL) - sb.st_mtime > 7*24*3600;
}
static void Ach_openInner(SDL_Surface* screen, Entry* entry) {
	RaCfg c;
	RaCfg_read(&c);
	if (!c.user[0] || !c.token[0] || !c.enabled) {
		Cheats_message(screen, "RetroAchievements is off.\nLog in from MaxUI Options.", (char*[]){ "B","BACK", NULL });
		return;
	}
	char list_path[256];
	Ach_listPath(entry->path, list_path, sizeof(list_path));
	mkdir(ACH_LIST_DIR, 0755);
	mkdir(ACH_BADGE_DIR, 0755);

	if (!exists(list_path) || (Ach_listStale(list_path) && (PLAT_isOnline() & 1))) {
		if (!(PLAT_isOnline() & 1)) {
			Cheats_message(screen, "Connect to Wi-Fi to\ndownload the achievements.", (char*[]){ "B","BACK", NULL });
			return;
		}
		pid_t pid = Ach_spawnFetch(entry->path);
		if (pid <= 0) {
			Cheats_message(screen, "Could not start the\ndownload.", (char*[]){ "B","BACK", NULL });
			return;
		}
		unsigned long t0 = SDL_GetTicks();
		int dirty = 1, done = 0, cancelled = 0;
		while (!quit && !done) {
			GFX_startFrame();
			PAD_poll();
			if (PAD_justPressed(BTN_B)) { cancelled = 1; break; }
			PWR_update(&dirty, NULL, NULL, NULL);
			if (Mu_hookWake(screen, &dirty)) continue;
			int st = 0;
			if (waitpid(pid, &st, WNOHANG) == pid) done = 1;
			if (SDL_GetTicks() - t0 > 55000) break;
			if (dirty) {
				GFX_clear(screen);
				GFX_blitMessage(font.large, "Downloading\nachievements...", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
				GFX_blitButtonGroup((char*[]){ "B","BACK", NULL }, 0, screen, 1);
				GFX_flip(screen);
				dirty = 0;
			}
			else GFX_sync();
		}
		if (!done) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }
		if (cancelled || quit) return;
		if (!exists(list_path)) {
			Cheats_message(screen, "No achievements found\nfor this game.", (char*[]){ "B","BACK", NULL });
			return;
		}
	}

	AchList l;
	if (!Ach_load(list_path, &l) || l.n == 0) {
		free(l.items);
		Cheats_message(screen, "No achievements for\nthis game.", (char*[]){ "B","BACK", NULL });
		return;
	}
	// Smart Wi-Fi: se bajan todas las imagenes que falten y se apaga el Wi-Fi antes de mostrar la lista
	if (ach_lease) { Ach_downloadAll(screen, &l); Ach_release(); }

	int count = l.n;
	int unlocked = 0;
	for (int i=0; i<count; i++) if (l.items[i].unlocked) unlocked++;

	int rh = SCALE1(PILL_SIZE);
	int icon = rh - SCALE1(6);
	int inset_y = SCALE1(3);
	int inset_x = SCALE1(12);
	int side = SCALE1(12);
	SDL_Surface** icons = calloc(count, sizeof(SDL_Surface*));

	int mw = screen->w - SCALE1(PADDING * 2);
	int ox = SCALE1(PADDING);
	int top = SCALE1(PADDING + PILL_SIZE);
	int avail = screen->h - top - SCALE1(PADDING) - 2 * SCALE1(12);
	int visible = avail / rh;
	if (visible < 3) visible = 3;
	if (visible > count) visible = count;

	int selected = 0, start = 0, dirty = 1, quit_menu = 0;
	pid_t dl = 0;
	unsigned long next_poll = 0;
	int online = PLAT_isOnline() & 1;

	while (!quit_menu && !quit) {
		GFX_startFrame();
		PAD_poll();
		unsigned long now = SDL_GetTicks();

		if (PAD_justRepeated(BTN_UP)) {
			selected -= 1;
			if (selected < 0) { selected = count - 1; start = MAX(0, count - visible); }
			else if (selected < start) start = selected;
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_DOWN)) {
			selected += 1;
			if (selected >= count) { selected = 0; start = 0; }
			else if (selected >= start + visible) start = selected - visible + 1;
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_L1)) {
			selected = MAX(0, selected - visible);
			start = MAX(0, start - visible);
			dirty = 1;
		}
		else if (PAD_justRepeated(BTN_R1)) {
			selected = MIN(count - 1, selected + visible);
			start = MIN(MAX(0, count - visible), start + visible);
			dirty = 1;
		}
		else if (PAD_justPressed(BTN_A)) {
			Ach_detail(screen, &l.items[selected]);
			dirty = 1;
		}
		else if (PAD_justPressed(BTN_B)) quit_menu = 1;

		PWR_update(&dirty, NULL, NULL, NULL);
		if (Mu_hookWake(screen, &dirty)) continue;

		// badges: se cargan en cuanto aparece el archivo; se descargan en segundo plano mientras se navega
		if (now >= next_poll) {
			next_poll = now + 400;
			online = PLAT_isOnline() & 1;
			for (int n=start; n<start+visible && n<count; n++) {
				if (icons[n] || !l.items[n].badge[0]) continue;
				char bp[220];
				Ach_badgeShowPath(&l.items[n], bp, sizeof(bp));
				if (exists(bp)) {
					icons[n] = Ach_badgeSurf(bp, icon, SCALE1(5));
					if (icons[n]) dirty = 1;
				}
			}
			if (dl > 0 && waitpid(dl, NULL, WNOHANG) == dl) dl = 0;
			if (dl == 0 && online) {
				int missing = 0;
				dl = Ach_spawnBadges(&l, selected, &missing);
			}
		}

		if (dirty) {
			GFX_clear(screen);

			char head[48];
			snprintf(head, sizeof(head), "Unlocked %d/%d", unlocked, count);
			SDL_Surface* text = TTF_RenderUTF8_Blended(font.tiny, head, COLOR_WHITE);
			SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
				SCALE1(PADDING + BUTTON_PADDING),
				SCALE1(PADDING) + (SCALE1(PILL_SIZE) - text->h) / 2
			});
			SDL_FreeSurface(text);

			char* desc = NULL;
			char desc_buf[300];
			int selected_row = selected - start;
			for (int n=start, j=0; n<start+visible; n++, j++) {
				AchItem* a = &l.items[n];
				int y = top + j * rh;
				SDL_Color color = a->unlocked ? COLOR_WHITE : COLOR_GRAY;

				char pts[24];
				snprintf(pts, sizeof(pts), "%u pts", a->points);
				int pts_w = 0;
				TTF_SizeUTF8(font.tiny, pts, &pts_w, NULL);

				int name_x = inset_x + icon + SCALE1(10);
				int max_name = mw - name_x - pts_w - side * 2 - SCALE1(8);
				char shown[160];
				int name_w = GFX_truncateText(font.small, a->title, shown, max_name, 0);

				if (j == selected_row) {
					GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){ox, y, mw, rh});
					GFX_blitPill(ASSET_WHITE_PILL, screen, &(SDL_Rect){ox, y, name_x + name_w + side, rh});
					color = COLOR_BLACK;
					snprintf(desc_buf, sizeof(desc_buf), "%s", a->desc);
					GFX_wrapText(font.tiny, desc_buf, SCALE1(240), 2);
					desc = desc_buf;
				}

				if (icons[n]) SDL_BlitSurface(icons[n], NULL, screen, &(SDL_Rect){ox + inset_x, y + inset_y});
				else SDL_FillRect(screen, &(SDL_Rect){ox + inset_x, y + inset_y, icon, icon}, SDL_MapRGB(screen->format, 34,34,34));

				text = TTF_RenderUTF8_Blended(font.small, shown, color);
				SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox + name_x, y + (rh - text->h) / 2});
				SDL_FreeSurface(text);

				text = TTF_RenderUTF8_Blended(font.tiny, pts, COLOR_WHITE);
				SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox + mw - pts_w - side, y + (rh - text->h) / 2});
				SDL_FreeSurface(text);
			}

			if (count > visible) {
				int sx = (screen->w - SCALE1(24)) / 2;
				int sy = SCALE1((PILL_SIZE - 4) / 2);
				if (start > 0) GFX_blitAsset(ASSET_SCROLL_UP, NULL, screen, &(SDL_Rect){sx, SCALE1(PADDING) + sy});
				if (start + visible < count) GFX_blitAsset(ASSET_SCROLL_DOWN, NULL, screen, &(SDL_Rect){sx, top + visible * rh + SCALE1(6)});
			}

			if (desc) {
				int w, h;
				GFX_sizeText(font.tiny, desc, SCALE1(12), &w, &h);
				GFX_blitText(font.tiny, desc, SCALE1(12), COLOR_WHITE, screen, &(SDL_Rect){
					(screen->w - w) / 2,
					screen->h - SCALE1(PADDING - 4) - h,
					w, h
				});
			}

			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}

	if (dl > 0) { kill(dl, SIGKILL); waitpid(dl, NULL, 0); }
	for (int n=0; n<count; n++) if (icons[n]) SDL_FreeSurface(icons[n]);
	free(icons);
	free(l.items);
}

static int Ach_missingCount(AchList* l) {
	int miss = 0;
	for (int k=0; k<l->n; k++) {
		AchItem* a = &l->items[k];
		char p[220];
		if (!a->badge[0]) continue;
		Ach_badgePath(a, p, sizeof(p));
		if (!exists(p)) miss++;
	}
	return miss;
}

// imagenes que faltan de verdad: una desbloqueada con la imagen bloqueada ya guardada se muestra con esa, no cuenta
static int Ach_missingShown(AchList* l) {
	int miss = 0;
	for (int k=0; k<l->n; k++) {
		AchItem* a = &l->items[k];
		char p[220];
		if (!a->badge[0]) continue;
		Ach_badgeShowPath(a, p, sizeof(p));
		if (!exists(p)) miss++;
	}
	return miss;
}

// baja todas las imagenes que faltan de la lista, con progreso; B salta la descarga
static void Ach_downloadAll(SDL_Surface* screen, AchList* l) {
	int total = Ach_missingCount(l);
	if (!total) return;
	unsigned long t0 = SDL_GetTicks();
	int dirty = 1, last_missing = total, stall = 0, miss = total;
	pid_t dl = 0;
	while (!quit) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_B)) break;
		PWR_update(&dirty, NULL, NULL, NULL);
		if (Mu_hookWake(screen, &dirty)) continue;
		if (SDL_GetTicks() - t0 > 90000) break;
		if (dl > 0 && waitpid(dl, NULL, WNOHANG) == dl) {
			dl = 0;
			miss = Ach_missingCount(l);
			if (miss == 0) break;
			if (miss >= last_missing) { if (++stall >= 2) break; } else stall = 0;
			last_missing = miss;
			dirty = 1;
		}
		if (dl == 0) {
			int m = 0;
			dl = Ach_spawnBadges(l, 0, &m);
			if (dl <= 0) break;
		}
		if (dirty) {
			char msg[64];
			snprintf(msg, sizeof(msg), "Downloading images...\n%d/%d", total - miss, total);
			GFX_clear(screen);
			GFX_blitMessage(font.large, msg, screen, &(SDL_Rect){0, 0, screen->w, screen->h});
			GFX_blitButtonGroup((char*[]){ "B","SKIP", NULL }, 0, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	if (dl > 0) { kill(dl, SIGKILL); waitpid(dl, NULL, 0); }
}

static void Ach_open(SDL_Surface* screen, Entry* entry) {
	ach_lease = 0;
	if (Smart_on() && !(PLAT_isOnline() & 1)) {
		RaCfg c;
		RaCfg_read(&c);
		if (c.user[0] && c.token[0] && c.enabled) {
			char lp[256];
			Ach_listPath(entry->path, lp, sizeof(lp));
			int need = !exists(lp) || Ach_listStale(lp);
			if (!need) {
				AchList l;
				if (Ach_load(lp, &l)) { need = Ach_missingShown(&l) > 0; free(l.items); }
			}
			// solo se enciende el Wi-Fi si falta la lista de logros o alguna imagen
			if (need && Smart_up(screen, "ach", 0)) ach_lease = 1;
		}
	}
	Ach_openInner(screen, entry);
	Ach_release();
}

#define MU_CLOCK(s) Clock_draw(s)
#define MU_MUTE(on) (nav_mute = (on))
#define MU_NAVMASK(m) (nav_mask = (m))
#define MU_UNLOCK_SOUND() Nav_play(SFX_UNLOCK, 0)
#define MU_CLICK() do { if (nav_active && !nav_mute && NavSound_isOn()) Nav_play(SFX_SCROLL, 1); } while (0)
#define MU_KEEPALIVE_EXTRA (net_ssh || net_http)
#include "music_ui.h"

// ---- Sync of the achievement lists when the games SD card changes ----
// At boot, if the card is not the one synced last time, a background child asks the RA server (ONE request) how many
// achievements each cached game has and re-downloads only the lists that are behind. The card is identified by its
// hardware serial and the result is kept on the system card (/storage), so it is not lost when the games card is swapped.
#define CARDSYNC_MARK "/storage/.maxui_cardsync"
#define CARDSYNC_TMP "/tmp/minui_cardsync.json"
#define CARDSYNC_MAX 600
#define CARDSYNC_GAMES 3000

typedef struct CsList { char file[256]; char rom[300]; unsigned game; int unlocked; int fetch; } CsList;
typedef struct CsGame { unsigned id; int awarded; } CsGame;

static void Cs_trim(char* s) { char* nl = strpbrk(s, "\r\n"); if (nl) *nl = '\0'; }

// serial of the card mounted at SDCARD_PATH ("" if it cannot be known)
static int Cs_cardId(char* out, size_t cap) {
	FILE* f = fopen("/proc/mounts", "r");
	char line[512], dev[64] = "";
	size_t best = 0;
	if (!f) return 0;
	while (fgets(line, sizeof(line), f)) {
		char d[128], mp[256];
		if (sscanf(line, "%127s %255s", d, mp) != 2) continue;
		size_t n = strlen(mp);
		if (strncmp(SDCARD_PATH, mp, n)) continue;
		if (n > 1 && SDCARD_PATH[n] != '\0' && SDCARD_PATH[n] != '/') continue;
		if (strncmp(d, "/dev/", 5)) continue;
		if (n >= best) { best = n; snprintf(dev, sizeof(dev), "%s", d + 5); }
	}
	fclose(f);
	if (!dev[0]) return 0;
	if (!strncmp(dev, "mmcblk", 6)) { char* p = strchr(dev + 6, 'p'); if (p) *p = '\0'; }
	else { size_t n = strlen(dev); while (n > 0 && dev[n-1] >= '0' && dev[n-1] <= '9') dev[--n] = '\0'; }
	char path[128], ser[48] = {0};
	snprintf(path, sizeof(path), "/sys/block/%s/device/serial", dev);
	getFile(path, ser, sizeof(ser));
	Cs_trim(ser);
	if (!ser[0]) return 0;
	snprintf(out, cap, "%s", ser);
	return 1;
}

// ROM paths of the Recents (lists written before the game id was stored are matched through them)
static int Cs_recents(char (*paths)[300], int cap) {
	FILE* f = fopen(RECENT_PATH, "r");
	char line[300];
	int n = 0;
	if (!f) return 0;
	while (n < cap && fgets(line, sizeof(line), f)) {
		Cs_trim(line);
		char* tab = strchr(line, '\t');
		if (tab) *tab = '\0';
		if (!line[0]) continue;
		snprintf(paths[n++], 300, "%s%s", SDCARD_PATH, line);
	}
	fclose(f);
	return n;
}

static int Cs_scan(CsList* ls) {
	DIR* d = opendir(ACH_LIST_DIR);
	struct dirent* e;
	int n = 0;
	static char rec[200][300];
	int nrec = -1;
	if (!d) return 0;
	while ((e = readdir(d)) && n < CARDSYNC_MAX) {
		size_t len = strlen(e->d_name);
		if (len < 5 || strcmp(e->d_name + len - 4, ".txt")) continue;
		CsList* l = &ls[n];
		memset(l, 0, sizeof(*l));
		snprintf(l->file, sizeof(l->file), ACH_LIST_DIR "/%s", e->d_name);
		FILE* f = fopen(l->file, "r");
		if (!f) continue;
		char line[700];
		while (fgets(line, sizeof(line), f)) {
			Cs_trim(line);
			if (!strncmp(line, "game=", 5)) l->game = (unsigned)strtoul(line + 5, NULL, 10);
			else if (!strncmp(line, "rom=", 4)) snprintf(l->rom, sizeof(l->rom), "%s", line + 4);
			else if (!strncmp(line, "unlocked=", 9)) l->unlocked = atoi(line + 9);
			else if (!strncmp(line, "a=", 2)) break;
		}
		fclose(f);
		if (!l->rom[0]) { // list from before: its ROM is found through the Recents
			if (nrec < 0) nrec = Cs_recents(rec, 200);
			for (int k = 0; k < nrec; k++) {
				char lp[256];
				Ach_listPath(rec[k], lp, sizeof(lp));
				if (!strcmp(lp, l->file)) { snprintf(l->rom, sizeof(l->rom), "%s", rec[k]); l->fetch = 1; break; }
			}
		}
		if (!l->rom[0] || !exists(l->rom)) continue; // another card's game, or unknown: skipped
		n++;
	}
	closedir(d);
	return n;
}

static int Cs_http(const char* url) {
	pid_t pid = fork();
	if (pid == 0) {
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
		execlp("curl", "curl", "-s", "-f", "--connect-timeout", "8", "--max-time", "25", "-A", "MinUI-RGB30/1.0",
			"-o", CARDSYNC_TMP, url, (char*)NULL);
		_exit(127);
	}
	if (pid < 0) return 0;
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// reads {"Results":[{"GameID":N,..."NumAwarded":M,...},...]}: appends to g; returns how many entries the page had (-1 = not a valid answer)
static int Cs_parse(const char* js, CsGame* g, int* ng, int cap) {
	const char* p = js;
	int cnt = 0;
	if (!strstr(js, "\"Results\"")) return -1;
	while ((p = strstr(p, "\"GameID\"")) != NULL) {
		const char* q = p + 8;
		while (*q == ' ' || *q == ':' || *q == '"') q++;
		unsigned id = (unsigned)strtoul(q, NULL, 10);
		const char* nx = strstr(q, "\"GameID\"");
		const char* na = strstr(q, "\"NumAwarded\"");
		int aw = 0;
		if (na && (!nx || na < nx)) { na += 12; while (*na == ' ' || *na == ':' || *na == '"') na++; aw = atoi(na); }
		if (id && *ng < cap) { g[*ng].id = id; g[*ng].awarded = aw; (*ng)++; }
		cnt++;
		p = q;
	}
	return cnt;
}

static int Cs_safe(const char* s) {
	if (!*s) return 0;
	for (; *s; s++) if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_' || *s == '.' || *s == '-')) return 0;
	return 1;
}

static void CardSync_child(void) {
	RaCfg c;
	char id[64], old[64] = {0};
	RaCfg_read(&c);
	if (!c.enabled || !Cs_safe(c.user) || !Cs_safe(c.apikey)) return;
	if (!Cs_cardId(id, sizeof(id))) return;
	getFile(CARDSYNC_MARK, old, sizeof(old));
	Cs_trim(old);
	if (!strcmp(id, old)) return; // same card as last time: nothing to do

	CsList* ls = calloc(CARDSYNC_MAX, sizeof(CsList));
	CsGame* gs = calloc(CARDSYNC_GAMES, sizeof(CsGame));
	if (!ls || !gs) { free(ls); free(gs); return; }
	int nl = Cs_scan(ls), ng = 0, held = 0, incomplete = 0, ok = 0;
	if (nl == 0) { putFile(CARDSYNC_MARK, id); goto done; } // no lists on this card yet: no network needed

	// network: Smart Wi-Fi brings it up for this child (own pid), otherwise it must already be coming up
	if (Wifi_isUp()) { if (Smart_on()) { Smart_call("lease", "cardsync", NULL); held = 1; } }
	else if (Smart_on()) { if (Smart_call("up", "cardsync", "20") != 0) { Smart_call("down", "cardsync", NULL); goto done; } held = 1; }
	else if (exists(WIFI_FLAG_PATH)) { for (int i = 0; i < 45 && !Wifi_isUp(); i++) sleep(1); if (!Wifi_isUp()) goto done; }
	else goto done;

	for (int off = 0, page = 0; page < 8; page++, off += 500) {
		char url[400];
		snprintf(url, sizeof(url), "https://retroachievements.org/API/API_GetUserCompletionProgress.php?z=%s&y=%s&u=%s&c=500&o=%d",
			c.user, c.apikey, c.user, off);
		unlink(CARDSYNC_TMP);
		if (!Cs_http(url)) break;
		FILE* f = fopen(CARDSYNC_TMP, "r");
		if (!f) break;
		fseek(f, 0, SEEK_END);
		long sz = ftell(f);
		rewind(f);
		if (sz <= 0 || sz > 4*1024*1024) { fclose(f); break; }
		char* js = malloc((size_t)sz + 1);
		if (!js) { fclose(f); break; }
		js[fread(js, 1, (size_t)sz, f)] = '\0';
		fclose(f);
		int cnt = Cs_parse(js, gs, &ng, CARDSYNC_GAMES);
		free(js);
		if (cnt < 0) break;
		ok = 1;
		if (cnt < 500) break;
	}
	unlink(CARDSYNC_TMP);
	if (!ok) goto done; // no valid answer (offline, bad key): it is tried again at the next boot

	time_t t0 = time(NULL);
	for (int i = 0; i < nl; i++) {
		if (!ls[i].fetch) {
			int aw = 0;
			for (int k = 0; k < ng; k++) if (gs[k].id == ls[i].game) { aw = gs[k].awarded; break; }
			ls[i].fetch = aw > ls[i].unlocked;
		}
		if (!ls[i].fetch) continue;
		if (time(NULL) - t0 > 180) { incomplete = 1; break; }
		pid_t pid = Ach_spawnFetch(ls[i].rom);
		if (pid <= 0) continue;
		time_t t1 = time(NULL);
		int st, done_ = 0;
		while (!done_) {
			if (waitpid(pid, &st, WNOHANG) == pid) done_ = 1;
			else if (time(NULL) - t1 > 45) { kill(pid, SIGKILL); waitpid(pid, &st, 0); incomplete = 1; done_ = 1; }
			else usleep(250000);
		}
	}
	if (!incomplete) putFile(CARDSYNC_MARK, id);
done:
	if (held) Smart_call("down", "cardsync", NULL);
	free(ls);
	free(gs);
}

static void CardSync_start(void) {
	RaCfg c;
	RaCfg_read(&c);
	if (!c.enabled || !c.user[0] || !c.apikey[0]) return;
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
		if (nice(10)) {}
		sleep(25); // after the boot has settled
		CardSync_child();
		_exit(0);
	}
}

int main (int argc, char *argv[]) {
	GFX_clockOwn = 1;
	// LOG_info("time from launch to:\n");
	// unsigned long main_begin = SDL_GetTicks();
	// unsigned long first_draw = 0;
	
	int cold_boot = !exists("/tmp/minui_wifi_boot"); // primera vez que abre MinUI desde que enciende la consola

	// una vez por arranque: si el Wi-Fi quedo guardado como encendido y no esta activo, se enciende
	if (!exists("/tmp/minui_wifi_boot")) {
		putFile("/tmp/minui_wifi_boot", "1");
		// si el usuario lo dejo encendido y no esta activo, se enciende de inmediato al iniciar
		if (Smart_on()) Smart_call("watch-start", "boot", NULL); // Smart Wi-Fi: el Wi-Fi no se enciende al arrancar
		else if (exists(WIFI_FLAG_PATH) && !Wifi_isUp())
			system("/bin/bash -c '. /etc/profile; wifictl enable' >/dev/null 2>&1 &");
		CardSync_start(); // if the games card changed since the last sync, the achievement lists are updated in the background
	}

	if (exists(NETCTL_BIN)) system("sh " NETCTL_BIN " bt-watch-start >/dev/null 2>&1 &"); // cada vez que abre MinUI: si Bluetooth esta encendido, vigila su inactividad

	if (autoResume()) return 0; // nothing to do
	
	simple_mode = exists(SIMPLE_MODE_PATH);

	LOG_info("MinUI\n");
	InitSettings();
	TZ_apply();
	
	SDL_Surface* screen = GFX_init(MODE_MAIN);
	// LOG_info("- graphics init: %lu\n", SDL_GetTicks() - main_begin);
	
	PAD_init();
	// LOG_info("- input init: %lu\n", SDL_GetTicks() - main_begin);
	
	PWR_init();
	if (!HAS_POWER_BUTTON && !simple_mode) PWR_disableSleep();
	// LOG_info("- power init: %lu\n", SDL_GetTicks() - main_begin);
	
	SDL_Surface* version = NULL;
	
	Menu_init();
	// LOG_info("- menu init: %lu\n", SDL_GetTicks() - main_begin);
	
	// now that (most of) the heavy lifting is done, take a load off
	PWR_setCPUSpeed(CPU_SPEED_MENU);
	GFX_setVsync(VSYNC_STRICT);

	Mu_init(screen);
	PAD_reset();
	if (cold_boot) GFX_transitionHold(500); // al encender, el panel tarda en mostrar imagen: se espera en negro y luego se revela
	GFX_transitionInRequest(); // el home se revela desde negro al arrancar o al volver de un juego
	int dirty = 1;
	int show_version = 0;
	int show_setting = 0; // 1=brightness,2=volume
	int was_online = PLAT_isOnline();
	
	// LOG_info("- loop start: %lu\n", SDL_GetTicks() - main_begin);
	if (Pico_isOn()) Pico_run(screen);
	if (!quit && mode_changed) Mode_goList();

	while (!quit) {
		// modo Hardcore: el inicio lo dibuja Hc_run hasta que se elige una opcion
		if (!show_version && Hc_isOn() && !hc_systems && stack->count==1) {
			int r = Hc_run(screen);
			if (quit) continue;
			if (r==1) openDirectory(FAUX_RECENT_PATH, 0);
			else if (r==2) { hc_systems = 1; dir_force = 1; }
			else {
				if (Pico_isOn()) Pico_run(screen);
				if (!quit && mode_changed) Mode_goList();
			}
			dirty = 1;
			continue;
		}

		GFX_startFrame();
		unsigned long now = SDL_GetTicks();
		
		PAD_poll();

		// live refresh: folders/files added or removed from File Transfer show up without leaving the list
		if (!show_version && !PAD_isPressed(BTN_UP) && !PAD_isPressed(BTN_DOWN) && !PAD_isPressed(BTN_LEFT) && !PAD_isPressed(BTN_RIGHT)) {
			Directory* before_top = top;
			if (Dir_liveRefresh(0)) {
				dirty = 1;
				if (top!=before_top) { sw_option = 0; sw_confirm = 0; sw_saves = 0; sw_del = 0; sw_sopt = 0; }
				if (top->entries->count>0) readyResume(top->entries->items[top->selected]);
			}
		}
			
		int selected = top->selected;
		int total = top->entries->count;
		
		PWR_update(&dirty, &show_setting, NULL, NULL);
		if (Mu_hook(screen, &dirty)) continue;
		
		int is_online = PLAT_isOnline();
		if (was_online!=is_online) dirty = 1;
		was_online = is_online;
		Clock_tick(&dirty);
		
		if (show_version) {
			if (PAD_justPressed(BTN_B) || PAD_tappedMenu(now)) {
				show_version = 0;
				dirty = 1;
				if (!HAS_POWER_BUTTON && !simple_mode) PWR_disableSleep();
			}
		}
		else {
			int in_switcher = total>0 && exactMatch(top->path, FAUX_RECENT_PATH);int sw_consumed = 0;
			if (PAD_tappedMenu(now)) {
				Options_open(screen);
				if (Pico_isOn() && !quit) Pico_run(screen);
				if (quit) continue;
				if (mode_changed) {
					Mode_goList();
					total = top->entries->count;
					selected = top->selected;
				}
				sw_consumed = 1;
				dirty = 1;
			}
						else if (in_switcher) {
				if (sw_saves) {
					Entry* cur = top->entries->items[top->selected];
					if (sw_del) {
						if (PAD_justPressed(BTN_A)) {
							sw_consumed = 1;
							dirty = 1;
							if (sw_slot==SW_AUTO_INDEX) {
								Switcher_startFresh(cur);
								total = top->entries->count;
							}
							else {
								Switcher_deleteState(cur, sw_slot);
								sw_del = 0;
							}
						}
						else if (PAD_justPressed(BTN_B)) {
							sw_del = 0;
							sw_consumed = 1;
							dirty = 1;
						}
					}
					else if (PAD_justPressed(BTN_LEFT)) {
						sw_slot = (sw_slot + SW_STATE_COUNT - 1) % SW_STATE_COUNT;
						dirty = 1;
					}
					else if (PAD_justPressed(BTN_RIGHT)) {
						sw_slot = (sw_slot + 1) % SW_STATE_COUNT;
						dirty = 1;
					}
					else if (PAD_justRepeated(BTN_UP) || PAD_justRepeated(BTN_DOWN)) {
						sw_sopt = !sw_sopt;
						dirty = 1;
					}
					else if (PAD_justPressed(BTN_B)) {
						sw_saves = 0;
						sw_consumed = 1;
						dirty = 1;
					}
					else if (PAD_justPressed(BTN_A)) {
						sw_consumed = 1;
						dirty = 1;
						if (Switcher_slotExists(cur, sw_slot)) {
							if (sw_sopt==0) {
								sw_force_slot = Switcher_slotNum(cur, sw_slot);
								Entry_open(cur);
								sw_force_slot = -1;
								total = top->entries->count;
							}
							else sw_del = 1;
						}
					}
				}
				else {
					Switcher_refreshItems(top->entries->items[top->selected]);
					if (PAD_justRepeated(BTN_UP)) {
						sw_option = (sw_option + sw_count - 1) % sw_count;
						dirty = 1;
					}
					else if (PAD_justRepeated(BTN_DOWN)) {
						sw_option = (sw_option + 1) % sw_count;
						dirty = 1;
					}
					else if (PAD_justPressed(BTN_LEFT)) {
						selected = selected>0 ? selected-1 : total-1;
						sw_option = 0;
					}
					else if (PAD_justPressed(BTN_RIGHT)) {
						selected = selected<total-1 ? selected+1 : 0;
						sw_option = 0;
					}

					if (PAD_justPressed(BTN_A)) {
						sw_consumed = 1;
						int action = sw_ids[sw_option];
						if (action==SW_PLAY) { // sin should_resume: carga el autoguardado
							Entry_open(top->entries->items[top->selected]);
							total = top->entries->count;
						}
						else if (action==SW_SAVES) {
							sw_saves = 1;
							sw_slot = 0;
							sw_sopt = 0;
							sw_del = 0;
							if (can_resume && Switcher_usesMinarch(top->entries->items[top->selected])) {
								char s[16];
								getFile(slot_path, s, 16);
								sw_slot = atoi(s);
								if (sw_slot<0 || sw_slot>=SW_SLOT_COUNT) sw_slot = 0;
							}
						}
						else if (action==SW_CHEATS) Cheats_open(screen, top->entries->items[top->selected]);
						else if (action==SW_SPLORE) Switcher_openSplore(top->entries->items[top->selected]);
						else if (action==SW_ACH) Ach_open(screen, top->entries->items[top->selected]);
						dirty = 1;
					}
				}
			}
			else if (total>0) {
				if (PAD_justRepeated(BTN_UP)) {
					if (selected==0 && !PAD_justPressed(BTN_UP)) {
						// stop at top
					}
					else {
						selected -= 1;
						if (selected<0) {
							selected = total-1;
							int start = total - MAIN_ROW_COUNT;
							top->start = (start<0) ? 0 : start;
							top->end = total; 
						}
						else if (selected<top->start) {
							top->start -= 1;
							top->end -= 1;
						}
					}
				}
				else if (PAD_justRepeated(BTN_DOWN)) {
					if (selected==total-1 && !PAD_justPressed(BTN_DOWN)) {
						// stop at bottom
					}
					else {
						selected += 1;
						if (selected>=total) {
							selected = 0;
							top->start = 0;
							top->end = (total<MAIN_ROW_COUNT) ? total : MAIN_ROW_COUNT;
						}
						else if (selected>=top->end) {
							top->start += 1;
							top->end += 1;
						}
					}
				}
				if (in_switcher) {
					if (PAD_justPressed(BTN_LEFT)) {
						selected -= 1;
						if (selected<0) selected = total-1;
					}
					else if (PAD_justPressed(BTN_RIGHT)) {
						selected += 1;
						if (selected>=total) selected = 0;
					}
				}
				else if (PAD_justRepeated(BTN_LEFT)) {
					selected -= MAIN_ROW_COUNT;
					if (selected<0) {
						selected = 0;
						top->start = 0;
						top->end = (total<MAIN_ROW_COUNT) ? total : MAIN_ROW_COUNT;
					}
					else if (selected<top->start) {
						top->start -= MAIN_ROW_COUNT;
						if (top->start<0) top->start = 0;
						top->end = top->start + MAIN_ROW_COUNT;
					}
				}
				else if (PAD_justRepeated(BTN_RIGHT)) {
					selected += MAIN_ROW_COUNT;
					if (selected>=total) {
						selected = total-1;
						int start = total - MAIN_ROW_COUNT;
						top->start = (start<0) ? 0 : start;
						top->end = total;
					}
					else if (selected>=top->end) {
						top->end += MAIN_ROW_COUNT;
						if (top->end>total) top->end = total;
						top->start = top->end - MAIN_ROW_COUNT;
					}
				}
			}
		
			if (PAD_justRepeated(BTN_L1) && !PAD_isPressed(BTN_R1) && !PWR_ignoreSettingInput(BTN_L1, show_setting)) { // previous alpha
				Entry* entry = top->entries->items[selected];
				int i = entry->alpha-1;
				if (i>=0) {
					selected = top->alphas->items[i];
					if (total>MAIN_ROW_COUNT) {
						top->start = selected;
						top->end = top->start + MAIN_ROW_COUNT;
						if (top->end>total) top->end = total;
						top->start = top->end - MAIN_ROW_COUNT;
					}
				}
			}
			else if (PAD_justRepeated(BTN_R1) && !PAD_isPressed(BTN_L1) && !PWR_ignoreSettingInput(BTN_R1, show_setting)) { // next alpha
				Entry* entry = top->entries->items[selected];
				int i = entry->alpha+1;
				if (i<top->alphas->count) {
					selected = top->alphas->items[i];
					if (total>MAIN_ROW_COUNT) {
						top->start = selected;
						top->end = top->start + MAIN_ROW_COUNT;
						if (top->end>total) top->end = total;
						top->start = top->end - MAIN_ROW_COUNT;
					}
				}
			}
	
			if (selected!=top->selected) {
				top->selected = selected;
				dirty = 1;
			}
	
						if (dirty && total>0) readyResume(top->entries->items[top->selected]);

			if (!sw_consumed && total>0 && PAD_justPressed(BTN_A)) {
				if (can_resume) {
					should_resume = 1;
				}
				Entry_open(top->entries->items[top->selected]);
				total = top->entries->count;
				dirty = 1;
				sw_option = 0; sw_confirm = 0; sw_saves = 0; sw_del = 0; sw_sopt = 0;

				if (total>0) readyResume(top->entries->items[top->selected]);
			}
			else if (!sw_consumed && PAD_justPressed(BTN_B) && stack->count>1) {
				closeDirectory();
				total = top->entries->count;
				dirty = 1;
				sw_option = 0; sw_confirm = 0; sw_saves = 0; sw_del = 0; sw_sopt = 0;
				if (total>0) readyResume(top->entries->items[top->selected]);
			}
			else if (!sw_consumed && PAD_justPressed(BTN_B) && stack->count==1 && Hc_isOn() && hc_systems) {
				hc_systems = 0; // vuelve al inicio del modo Hardcore
				dirty = 1;
			}
		}
		
		
		// el inicio del modo RA lo dibuja Hc_run: no dibujar antes la lista de sistemas (evita un parpadeo)
		if (!show_version && Hc_isOn() && !hc_systems && stack->count==1) { GFX_sync(); continue; }

		if (dirty) {
			GFX_clear(screen);

			int switcher = !show_version && total>0 && exactMatch(top->path, FAUX_RECENT_PATH);
			
			int ox;
			int oy;
			
			// simple thumbnail support a thumbnail for a file or folder named NAME.EXT needs a corresponding /.res/NAME.EXT.png 
			// that is no bigger than platform FIXED_HEIGHT x FIXED_HEIGHT
			int had_thumb = 0;
			if (!show_version && total>0 && !switcher) {
				Entry* entry = top->entries->items[top->selected];
				char res_path[MAX_PATH];
				
				char res_root[MAX_PATH];
				strcpy(res_root, entry->path);
				
				char tmp_path[MAX_PATH];
				strcpy(tmp_path, entry->path);
				char* res_name = strrchr(tmp_path, '/') + 1;

				char* tmp = strrchr(res_root, '/');
				tmp[0] = '\0';
				
				sprintf(res_path, "%s/.res/%s.png", res_root, res_name);
				LOG_info("res_path: %s\n", res_path);
				if (exists(res_path)) {
					had_thumb = 1;
					SDL_Surface* thumb = IMG_Load(res_path);
					ox = MAX(FIXED_WIDTH - FIXED_HEIGHT, (FIXED_WIDTH - thumb->w));
					oy = (FIXED_HEIGHT - thumb->h) / 2;
					SDL_BlitSurface(thumb, NULL, screen, &(SDL_Rect){ox,oy});
					SDL_FreeSurface(thumb);
				}
			}
			
			int ow = GFX_blitHardwareGroup(screen, show_setting);
			Clock_draw(screen);
			
			if (show_version) {
				if (!version) {
					char release[256];
					getFile(ROOT_SYSTEM_PATH "/version.txt", release, 256);
					
					char *tmp,*commit;
					commit = strrchr(release, '\n');
					commit[0] = '\0';
					commit = strrchr(release, '\n')+1;
					tmp = strchr(release, '\n');
					tmp[0] = '\0';
					
					// TODO: not sure if I want bare PLAT_* calls here
					char* extra_key = "Model";
					char* extra_val = PLAT_getModel(); 
					
					SDL_Surface* release_txt = TTF_RenderUTF8_Blended(font.large, "Release", COLOR_DARK_TEXT);
					SDL_Surface* version_txt = TTF_RenderUTF8_Blended(font.large, release, COLOR_WHITE);
					SDL_Surface* commit_txt = TTF_RenderUTF8_Blended(font.large, "Commit", COLOR_DARK_TEXT);
					SDL_Surface* hash_txt = TTF_RenderUTF8_Blended(font.large, commit, COLOR_WHITE);
					
					SDL_Surface* key_txt = TTF_RenderUTF8_Blended(font.large, extra_key, COLOR_DARK_TEXT);
					SDL_Surface* val_txt = TTF_RenderUTF8_Blended(font.large, extra_val, COLOR_WHITE);
					
					int l_width = 0;
					int r_width = 0;
					
					if (release_txt->w>l_width) l_width = release_txt->w;
					if (commit_txt->w>l_width) l_width = commit_txt->w;
					if (key_txt->w>l_width) l_width = commit_txt->w;

					if (version_txt->w>r_width) r_width = version_txt->w;
					if (hash_txt->w>r_width) r_width = hash_txt->w;
					if (val_txt->w>r_width) r_width = val_txt->w;
					
					#define VERSION_LINE_HEIGHT 24
					int x = l_width + SCALE1(8);
					int w = x + r_width;
					int h = SCALE1(VERSION_LINE_HEIGHT*4);
					version = SDL_CreateRGBSurface(0,w,h,16,0,0,0,0);
					
					SDL_BlitSurface(release_txt, NULL, version, &(SDL_Rect){0, 0});
					SDL_BlitSurface(version_txt, NULL, version, &(SDL_Rect){x,0});
					SDL_BlitSurface(commit_txt, NULL, version, &(SDL_Rect){0,SCALE1(VERSION_LINE_HEIGHT)});
					SDL_BlitSurface(hash_txt, NULL, version, &(SDL_Rect){x,SCALE1(VERSION_LINE_HEIGHT)});
					
					SDL_BlitSurface(key_txt, NULL, version, &(SDL_Rect){0,SCALE1(VERSION_LINE_HEIGHT*3)});
					SDL_BlitSurface(val_txt, NULL, version, &(SDL_Rect){x,SCALE1(VERSION_LINE_HEIGHT*3)});
					
					SDL_FreeSurface(release_txt);
					SDL_FreeSurface(version_txt);
					SDL_FreeSurface(commit_txt);
					SDL_FreeSurface(hash_txt);
					SDL_FreeSurface(key_txt);
					SDL_FreeSurface(val_txt);
				}
				SDL_BlitSurface(version, NULL, screen, &(SDL_Rect){(screen->w-version->w)/2,(screen->h-version->h)/2});
				
				// buttons (duped and trimmed from below)
				if (show_setting && !GetHDMI()) GFX_blitHardwareHints(screen, show_setting);
				else GFX_blitButtonGroup((char*[]){ "L3/R3","MENU",  NULL }, 0, screen, 0);
				
				GFX_blitButtonGroup((char*[]){ "B","BACK",  NULL }, 0, screen, 1);
			}
			else {
				// list
				if (switcher) {
					Switcher_draw(screen, ow, top->entries->items[top->selected], top->selected, total);
				}
				else if (total>0) {
					
					int selected_row = top->selected - top->start;
					for (int i=top->start,j=0; i<top->end; i++,j++) {
						Entry* entry = top->entries->items[i];
						char* entry_name = entry->name;
						char* entry_unique = entry->unique;
						int available_width = (had_thumb && j!=selected_row ? ox : screen->w) - SCALE1(PADDING * 2);
						if (i==top->start && !(had_thumb && j!=selected_row)) available_width -= ow; // 
					
						SDL_Color text_color = COLOR_WHITE;
					
						trimSortingMeta(&entry_name);
					
						char display_name[256];
						int text_width = GFX_truncateKeepTag(font.large, entry_unique ? entry_unique : entry_name, display_name, available_width, SCALE1(BUTTON_PADDING*2));
						int max_width = MIN(available_width, text_width);
						if (j==selected_row) {
							GFX_blitPill(ASSET_WHITE_PILL, screen, &(SDL_Rect){
								SCALE1(PADDING),
								SCALE1(PADDING+(j*PILL_SIZE)),
								max_width,
								SCALE1(PILL_SIZE)
							});
							text_color = COLOR_BLACK;
						}
						else if (entry->unique) {
							trimSortingMeta(&entry_unique);
							char unique_name[256];
							GFX_truncateKeepTag(font.large, entry_unique, unique_name, available_width, SCALE1(BUTTON_PADDING*2));
						
							SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, unique_name, COLOR_DARK_TEXT);
							SDL_BlitSurface(text, &(SDL_Rect){
								0,
								0,
								max_width-SCALE1(BUTTON_PADDING*2),
								text->h
							}, screen, &(SDL_Rect){
								SCALE1(PADDING+BUTTON_PADDING),
								SCALE1(PADDING+(j*PILL_SIZE)+4)
							});
						
							GFX_truncateKeepTag(font.large, entry_name, display_name, available_width, SCALE1(BUTTON_PADDING*2));
						}
						SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, display_name, text_color);
						SDL_BlitSurface(text, &(SDL_Rect){
							0,
							0,
							max_width-SCALE1(BUTTON_PADDING*2),
							text->h
						}, screen, &(SDL_Rect){
							SCALE1(PADDING+BUTTON_PADDING),
							SCALE1(PADDING+(j*PILL_SIZE)+4)
						});
						SDL_FreeSurface(text);
					}
				}
				else {
					// TODO: for some reason screen's dimensions end up being 0x0 in GFX_blitMessage...
					GFX_blitMessage(font.large, "Empty folder", screen, &(SDL_Rect){0,0,screen->w,screen->h}); //, NULL);
				}
				char* a_label = "OPEN";
				if (switcher && (sw_saves || sw_ids[sw_option]==SW_PLAY)) a_label = "OKAY";

				// buttons
				if (show_setting && !GetHDMI()) GFX_blitHardwareHints(screen, show_setting);
				//else if (can_resume) GFX_blitButtonGroup((char*[]){ "X","RESUME",  NULL }, 0, screen, 0);
				else GFX_blitButtonGroup((char*[]){ 
					"L3/R3","MENU",  
					NULL }, 0, screen, 0);
			
				if (total==0) {
					if (stack->count>1) {
						GFX_blitButtonGroup((char*[]){ "B","BACK",  NULL }, 0, screen, 1);
					}
				}
				else {
					if (stack->count>1) {
						GFX_blitButtonGroup((char*[]){ "B","BACK", "A",a_label, NULL }, 1, screen, 1);
					}
					else {
				        GFX_blitButtonGroup((char*[]){ "A",a_label, NULL }, 0, screen, 1);
					}
				}
			}

			if (!show_version) Mu_drawBar(screen, -1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
		
		// if (!first_draw) {
		// 	first_draw = SDL_GetTicks();
		// 	LOG_info("- first draw: %lu\n", first_draw - main_begin);
		// }
		
		// handle HDMI change
		static int had_hdmi = -1;
		int has_hdmi = GetHDMI();
		if (had_hdmi==-1) had_hdmi = has_hdmi;
		if (has_hdmi!=had_hdmi) {
			had_hdmi = has_hdmi;

			Entry* entry = top->entries->items[top->selected];
			LOG_info("restarting after HDMI change... (%s)\n", entry->path);
			saveLast(entry->path); // NOTE: doesn't work in Recents (by design)
			sleep(4);
			quit = 1;
		}
	}
	
	if (version) SDL_FreeSurface(version);

	Menu_quit();
	PWR_quit();
	PAD_quit();
	GFX_quit();
	QuitSettings();
}