// guide_index.h: finds the table of contents of a text guide and the line each entry points to.
// Shared by guide_reader.h (minarch) and guide_nds.h (overlay). No SDL, works on text + line offsets.
//
// TOC lines understood (all with a code that is also printed at the section heading):
//   "Title ........ [code]"     "Title        [code]"      "[code] Title"
//   "VI.3 ........ Title"       "5C .......... Title"
// The code is searched after the TOC as "[code]" / "(code)" / "<code>" in a heading-looking line
// (next to a ==== / ---- separator), then by the title text.
#ifndef GUIDE_INDEX_H
#define GUIDE_INDEX_H

#include <string.h>
#include <ctype.h>
#include <stdio.h>

#define GI_MAX        500
#define GI_SCAN       1500   // the TOC is looked for in the first lines only
#define GI_WORK_LIMIT 6000000
#define GI_LINES      300000

typedef struct {
	char title[100];   // text shown in the index
	char code[28];
	int  line;         // target line (-1 for group headings)
	int  level;        // 0..3
	int  head;         // 1: group heading, not selectable
} GiEntry;

static GiEntry gi_e[GI_MAX];
static int gi_n = 0;

typedef struct { const char* text; const int* off; int n; } GiSrc;
#define GI_LINE(s, i) ((s)->text + (s)->off[i])

static int Gi_isSepLine(const char* p) {
	while (*p == ' ') p++;
	int n = 0;
	for (; *p; p++) {
		if (*p == ' ') { const char* q = p; while (*q == ' ') q++; if (*q) return 0; break; }
		if (!strchr("=-_*#~+", *p)) return 0;
		n++;
	}
	return n >= 10;
}

static void Gi_norm(const char* in, char* out, int cap) { // lowercase alnum only (UTF-8 bytes kept)
	int o = 0;
	for (; *in && o < cap - 1; in++) {
		unsigned char c = (unsigned char)*in;
		if (c >= 0x80) out[o++] = (char)c;
		else if (isalnum(c)) out[o++] = (char)tolower(c);
	}
	out[o] = 0;
}

static void Gi_copyTrim(char* out, int cap, const char* s, const char* e) { // [s,e) trimmed, spaces collapsed, UTF-8 safe
	while (s < e && (*s == ' ' || *s == '\t')) s++;
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
	int o = 0, sp = 0;
	for (; s < e; s++) {
		if (*s == ' ' || *s == '\t') { sp = 1; continue; }
		if (sp && o > 0) { if (o < cap - 1) out[o++] = ' '; }
		sp = 0;
		if (o < cap - 1) out[o++] = *s;
	}
	if (o >= cap - 1) { while (o > 0 && ((unsigned char)out[o] & 0xC0) == 0x80) o--; }
	out[o] = 0;
}

static int Gi_isCodeTok(const char* s) { // short token without spaces: VI.1, 5C, 1.2.3, be01
	int n = 0, an = 0;
	for (; *s; s++, n++) {
		unsigned char c = (unsigned char)*s;
		if (isalnum(c)) an++;
		else if (c != '.' && c != '-' && c != '_') return 0;
	}
	return n >= 1 && n <= 14 && an >= 1;
}

// "[x]" "(x)" "<x>" -> x (returns 1), else 0
static int Gi_bracketed(const char* s, char* out, int cap) {
	size_t l = strlen(s);
	if (l < 3 || l > 24) return 0;
	char o = s[0], c = s[l - 1];
	if (!((o == '[' && c == ']') || (o == '(' && c == ')') || (o == '<' && c == '>'))) return 0;
	Gi_copyTrim(out, cap, s + 1, s + l - 1);
	if (!out[0] || strchr(out, ' ')) return 0;
	return 1;
}

// is this line a TOC entry? fills title/code, leftcode (code printed before the title), indent
static int Gi_parseLine(const char* line, char* title, int tcap, char* code, int ccap, int* leftcode, int* indent) {
	char buf[260];
	size_t len = strlen(line);
	if (len < 4 || len > 220) return 0;
	snprintf(buf, sizeof(buf), "%s", line);
	while (len && (buf[len - 1] == ' ' || buf[len - 1] == '\r' || buf[len - 1] == '\t')) buf[--len] = 0;
	const char* p = buf;
	int ind = 0;
	while (*p == ' ') { p++; ind++; }
	if ((*p == '-' || *p == '*' || *p == '>' || *p == 'o' || *p == '+') && p[1] == ' ') { p += 2; ind++; while (*p == ' ') { p++; ind++; } }
	if (!*p) return 0;
	*leftcode = 0;
	char l[200], r[200], inner[40];
	// dot leader
	const char* d = NULL;
	for (const char* q = p; *q; q++) if (q[0] == '.' && q[1] == '.' && q[2] == '.') { d = q; break; }
	if (d) {
		const char* e = d;
		while (*e == '.') e++;
		Gi_copyTrim(l, sizeof(l), p, d);
		Gi_copyTrim(r, sizeof(r), e, p + strlen(p));
		if (!l[0] || !r[0]) return 0;
		if (Gi_bracketed(r, inner, sizeof(inner)) && l[0]) { snprintf(code, ccap, "%s", inner); snprintf(title, tcap, "%s", l); }
		else if (Gi_isCodeTok(l) && strlen(r) >= 2) { snprintf(code, ccap, "%s", l); snprintf(title, tcap, "%s", r); *leftcode = 1; }
		else if (Gi_bracketed(l, inner, sizeof(inner)) && strlen(r) >= 2) { snprintf(code, ccap, "%s", inner); snprintf(title, tcap, "%s", r); *leftcode = 0; }
		else if (Gi_isCodeTok(r) && !isdigit((unsigned char)r[0]) && strlen(l) >= 3 && !Gi_isCodeTok(l)) { snprintf(code, ccap, "%s", r); snprintf(title, tcap, "%s", l); }
		else return 0;
		*indent = ind;
		return 1;
	}
	// "[code] Title"
	if (*p == '[' || *p == '(') {
		char close = *p == '[' ? ']' : ')';
		const char* q = strchr(p, close);
		if (q && q - p <= 22 && q[1] == ' ') {
			Gi_copyTrim(l, sizeof(l), p + 1, q);
			Gi_copyTrim(r, sizeof(r), q + 1, p + strlen(p));
			if (l[0] && !strchr(l, ' ') && strlen(r) >= 3) { snprintf(code, ccap, "%s", l); snprintf(title, tcap, "%s", r); *indent = ind; *leftcode = 1; return 1; }
		}
	}
	// "Title      [code]"
	{
		size_t n = strlen(p);
		if (n > 6 && (p[n - 1] == ']' || p[n - 1] == ')' || p[n - 1] == '>')) {
			char open = p[n - 1] == ']' ? '[' : (p[n - 1] == ')' ? '(' : '<');
			const char* q = p + n - 1;
			while (q > p && *q != open) q--;
			if (*q == open && q > p + 3 && q[-1] == ' ' && q[-2] == ' ' && q[-3] == ' ') {
				Gi_copyTrim(r, sizeof(r), q, p + n);
				Gi_copyTrim(l, sizeof(l), p, q);
				if (Gi_bracketed(r, inner, sizeof(inner)) && strlen(l) >= 2) { snprintf(code, ccap, "%s", inner); snprintf(title, tcap, "%s", l); *indent = ind; return 1; }
			}
		}
	}
	return 0;
}

static int Gi_findBracketCode(const char* line, const char* code) {
	static const char pairs[3][2] = { { '[', ']' }, { '(', ')' }, { '<', '>' } };
	size_t cl = strlen(code);
	for (int k = 0; k < 3; k++) {
		for (const char* p = line; (p = strchr(p, pairs[k][0])); p++) {
			const char* q = p + 1;
			while (*q == ' ') q++;
			if (!strncmp(q, code, cl)) {
				const char* e = q + cl;
				while (*e == ' ') e++;
				if (*e == pairs[k][1]) return 1;
			}
		}
	}
	return 0;
}

// builds gi_e[] for the document; returns the number of selectable entries (0 = no index found)
static int Gi_build(const char* text, const int* off, int n) {
	GiSrc src = { text, off, n };
	GiSrc* s = &src;
	gi_n = 0;
	int scan = n < GI_SCAN ? n : GI_SCAN;

	// 1. the TOC block: consecutive entry lines (gaps for group headings and blank lines are allowed)
	int first = -1, last = -1, ne = 0;
	static int e_line[GI_MAX], e_ind[GI_MAX], e_left[GI_MAX];
	static char e_title[GI_MAX][100], e_code[GI_MAX][28];
	int gap = 0;
	for (int i = 0; i < scan && ne < GI_MAX; i++) {
		char t[100], c[28]; int lc = 0, ind = 0;
		const char* ln = GI_LINE(s, i);
		if (Gi_parseLine(ln, t, sizeof(t), c, sizeof(c), &lc, &ind)) {
			int dup = 0;
			for (int k = 0; k < ne; k++) if (!strcmp(e_code[k], c)) { dup = 1; break; }
			int after_sep = 0;
			for (int b = i - 1; b >= 0 && b >= i - 3; b--) { const char* x = GI_LINE(s, b); while (*x == ' ') x++; if (!*x) continue; after_sep = Gi_isSepLine(x); break; }
			if (first >= 0 && (dup || after_sep)) break;   // the first heading of the body repeats a code
			if (first < 0) first = i;
			last = i;
			e_line[ne] = i; e_ind[ne] = ind; e_left[ne] = lc;
			snprintf(e_title[ne], sizeof(e_title[0]), "%s", t);
			snprintf(e_code[ne], sizeof(e_code[0]), "%s", c);
			ne++;
			gap = 0;
		}
		else if (first >= 0) { if (++gap > 8) break; }
	}
	if (ne < 4) return 0;

	// 2. heading-looking lines after the TOC: within 2 lines of a ====/---- separator, or decorated lines like <>=(V.1)=====<>
	static int hl[16384];
	static unsigned char hflag[GI_LINES];
	int nh = 0, nl = n < GI_LINES ? n : GI_LINES;
	memset(hflag, 0, (size_t)nl);
	for (int i = last + 1; i < nl; i++) {
		const char* ln = GI_LINE(s, i);
		if (Gi_isSepLine(ln)) { for (int b = i - 2; b <= i + 2; b++) if (b > last && b < nl) hflag[b] = 1; continue; }
		int dec = 0;
		for (const char* c = ln; *c; c++) if (*c == '=' || *c == '-' || *c == '_' || *c == '*' || *c == '~') dec++;
		if (dec >= 8 && strpbrk(ln, "([<")) hflag[i] = 1;
	}
	for (int i = last + 1; i < nl && nh < 16384; i++) if (hflag[i]) hl[nh++] = i;
	long work = 0;
	int prev = -1;
	int line_of[GI_MAX];
	for (int k = 0; k < ne; k++) {
		line_of[k] = -1;
		int start = prev >= 0 ? prev + 1 : last + 1;
		for (int attempt = 0; attempt < 2 && line_of[k] < 0; attempt++) {
			if (attempt == 1) { if (prev < 0) break; start = last + 1; }
			// pass 1: code in brackets inside a heading line
			for (int h = 0; h < nh && work < GI_WORK_LIMIT; h++) {
				if (hl[h] < start) continue;
				work += 8;
				if (Gi_findBracketCode(GI_LINE(s, hl[h]), e_code[k])) { line_of[k] = hl[h]; break; }
			}
			// pass 2: the title inside a heading line (the line is mostly the title)
			if (line_of[k] < 0 && attempt == 0) {
				char nt[100]; Gi_norm(e_title[k], nt, sizeof(nt));
				if (strlen(nt) >= 5) for (int h = 0; h < nh && work < GI_WORK_LIMIT; h++) {
					if (hl[h] < start) continue;
					char nl[300]; Gi_norm(GI_LINE(s, hl[h]), nl, sizeof(nl));
					work += 40;
					if (strlen(nl) <= strlen(nt) + 24 && strstr(nl, nt)) { line_of[k] = hl[h]; break; }
				}
			}
			// pass 3: a short line that is the title (optionally with its code in front), after a blank line
			if (line_of[k] < 0 && attempt == 0) {
				char nt[100], nct[140]; Gi_norm(e_title[k], nt, sizeof(nt));
				snprintf(nct, sizeof(nct), "%s", e_code[k]); Gi_norm(nct, nct, sizeof(nct));
				strncat(nct, nt, sizeof(nct) - strlen(nct) - 1);
				if (strlen(nt) >= 4) for (int i = start; i < n && work < GI_WORK_LIMIT; i++) {
					const char* ln = GI_LINE(s, i);
					work++;
					if (!*ln || strlen(ln) > 90) continue;
					if (i > 0) { const char* pl = GI_LINE(s, i - 1); const char* q = pl; while (*q == ' ') q++; if (*q) continue; }
					char nl[140]; Gi_norm(ln, nl, sizeof(nl)); work += 10;
					if (!strcmp(nl, nt) || !strcmp(nl, nct)) { line_of[k] = i; break; }
				}
			}
		}
		if (line_of[k] >= 0) prev = line_of[k];
	}

	// 3. final list: group headings (plain uppercase lines inside the TOC) + resolved entries
	int minind = 1 << 20;
	for (int k = 0; k < ne; k++) if (line_of[k] >= 0 && e_ind[k] < minind) minind = e_ind[k];
	int resolved = 0, kept = -1;
	for (int k = 0; k < ne; k++) {
		if (line_of[k] < 0 || line_of[k] < kept) continue;
		kept = line_of[k];
		if (gi_n < GI_MAX - 1) { // heading between the previous entry line and this one
			for (int i = (k > 0 ? e_line[k - 1] + 1 : (e_line[0] > 2 ? e_line[0] - 3 : 0)); i < e_line[k]; i++) {
				const char* ln = GI_LINE(s, i);
				const char* q = ln; while (*q == ' ') q++;
				int up = 0, lo = 0;
				for (const char* c = q; *c; c++) { if (isupper((unsigned char)*c)) up++; else if (islower((unsigned char)*c)) lo++; }
				if (*q && up >= 3 && lo * 3 < up && strlen(q) <= 60 && !Gi_isSepLine(q) && !strchr(q, '|') && !strstr(q, "..")) {
					GiEntry* g = &gi_e[gi_n++];
					memset(g, 0, sizeof(*g));
					Gi_copyTrim(g->title, sizeof(g->title), q, q + strlen(q));
					g->line = -1; g->head = 1;
				}
			}
		}
		if (gi_n >= GI_MAX) break;
		GiEntry* g = &gi_e[gi_n++];
		memset(g, 0, sizeof(*g));
		if (e_left[k]) snprintf(g->title, sizeof(g->title), "%s  %s", e_code[k], e_title[k]);
		else snprintf(g->title, sizeof(g->title), "%s", e_title[k]);
		snprintf(g->code, sizeof(g->code), "%s", e_code[k]);
		g->line = line_of[k];
		int lv = (e_ind[k] - minind) / 2;
		g->level = lv < 0 ? 0 : (lv > 3 ? 3 : lv);
		g->head = 0;
		resolved++;
	}
	if (resolved < 3) { gi_n = 0; return 0; }
	return resolved;
}

// first selectable entry at or after i going in dir; returns -1 if none
static int Gi_step(int i, int dir) {
	while (i >= 0 && i < gi_n && gi_e[i].head) i += dir;
	return (i >= 0 && i < gi_n) ? i : -1;
}
// index of the entry of the section being read (last entry whose line <= cur)
static int Gi_current(int cur) {
	int best = Gi_step(0, 1);
	for (int i = 0; i < gi_n; i++) if (!gi_e[i].head && gi_e[i].line <= cur) best = i;
	return best < 0 ? 0 : best;
}

// move the index selection `step` entries in dir, landing on a selectable one
static int Gi_move(int sel, int dir, int step) {
	int t = sel + dir * step;
	if (t < 0) t = 0;
	if (t > gi_n - 1) t = gi_n - 1;
	int k = Gi_step(t, dir);
	if (k < 0) k = Gi_step(t, -dir);
	return k < 0 ? sel : k;
}
// first visible entry so that sel is inside the `rows` visible ones (a group heading right above stays in view)
static int Gi_fixTop(int sel, int top, int rows) {
	if (sel < top) top = (sel > 0 && gi_e[sel - 1].head) ? sel - 1 : sel;
	if (sel > top + rows - 1) top = sel - rows + 1;
	if (top > gi_n - rows) top = gi_n - rows;
	if (top < 0) top = 0;
	return top;
}

#endif
