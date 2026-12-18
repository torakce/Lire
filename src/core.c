/*
 * core.c — moteur de la visionneuse Lire (portable : Windows / Linux)
 *
 * Principe :
 *  - Chaque page est analysée UNE seule fois (thread "chargeur") en une
 *    display list MuPDF. Les rendus suivants rejouent cette liste, ce qui évite
 *    de ré-interpréter le PDF à chaque zoom.
 *  - L'affichage est découpé en tuiles de 512 px rendues en parallèle par
 *    plusieurs threads. Les tuiles sont calculées sur une grille de niveaux
 *    alignée sur les crans de la molette (x1,26) : un cran de molette tombe
 *    pile sur un niveau déjà calculé, et revenir en arrière ne recalcule rien.
 *  - Une fois la zone visible nette, on anticipe en tâche de fond : couronne
 *    autour de l'écran, cran de zoom suivant et précédent, puis le reste de la
 *    page (dans la limite d'un budget mémoire proportionnel à la RAM).
 *  - Pendant un zoom, la carte graphique ré-étire instantanément ce qui est
 *    déjà calculé, puis les tuiles nettes arrivent au fur et à mesure. Les rendus
 *    devenus inutiles sont interrompus immédiatement (fz_cookie.abort).
 *  - Toutes les pages sont analysées en tâche de fond (plusieurs threads, chacun
 *    avec sa propre instance du document), la page affichée en premier.
 *  - Onglets : chaque document (Tab) garde son état complet (zoom, position,
 *    rotation, cache). Les threads ne travaillent que pour l'onglet affiché ;
 *    un onglet mis en arrière-plan conserve juste ce qui était à l'écran, d'où
 *    un retour instantané.
 */
#include "core.h"
#include "gfx.h"
#include "thread.h"

#include <mupdf/fitz.h>
#include <mupdf/ucdn.h>
#include <mupdf/pdf.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TILE 512
#define LPO 768                    /* niveaux de zoom par octave (pas de 0,09 %) */
#define GRID 256                   /* un cran de molette = 2^(1/3) = x1,26 ; grille des niveaux de rendu */
#define PREVIEW_MAX 1024           /* côté max de l'aperçu basse résolution */
#define MAX_WORKERS 32
#define MAX_LOADERS 3
#define HASH_SIZE 8192
#define TILE_BYTES ((size_t)TILE * TILE * 4)
#define MAX_CLOSED 20              /* historique des onglets fermés (Ctrl+Maj+T) */
#define PREVIEW_LEVEL INT_MIN
#define BG_COLOR 0x3c3f43
#define MAX_RECENT 40              /* fichiers gardés dans l'historique (page d'accueil) */
#define THUMB_PX 400               /* plus grand côté d'une miniature (réduite à l'affichage) */

enum { L_NONE, L_QUEUED, L_BUILDING, L_READY, L_ERROR };
enum { J_IDLE, J_QUEUED, J_RUNNING, J_DONE, J_READY, J_FAILED };
/* forme compacte d'une tuile calculée : unie (aucun pixel gardé), niveaux de gris ou couleur, compressée ou non */
enum { PK_NONE, PK_FLAT, PK_GRAY, PK_GRAY_RAW, PK_COLOR, PK_COLOR_RAW };
enum { FIT_NONE, FIT_PAGE, FIT_WIDTH };
enum { DRAG_NONE, DRAG_PAN, DRAG_ZOOM, DRAG_VBAR, DRAG_HBAR, DRAG_AUTO, DRAG_SELECT, DRAG_FIND };
enum { HIT_NONE = 0, HIT_PLUS, HIT_OPENWITH, HIT_VIEW, HIT_ROT_CCW, HIT_ROT_CW, HIT_PROPS, HIT_TAB = 100000, HIT_CLOSE = 200000 };

typedef struct Job Job;
typedef struct Tab Tab;

struct Job {
	Tab *tab;
	int page, level, tx, ty;
	int state;              /* protégé par mu */
	int dropped;            /* job retiré du cache pendant son rendu : le thread le libère */
	fz_cookie cookie;
	fz_irect rect;          /* rectangle en pixels dans l'espace du niveau */
	fz_matrix ctm;
	double scale;
	/* Une tuile calculée est gardée compressée en mémoire ; elle n'a de texture que
	   lorsqu'elle est à l'écran ou sur le point d'y être (voir promote). */
	unsigned char *pk;      /* pixels compressés (NULL pour une tuile unie) */
	size_t pk_bytes;
	int fmt;                /* PK_* */
	unsigned flat;          /* couleur ARGB d'une tuile unie */
	void *tex;
	int notex;              /* la carte graphique a refusé la texture */
	unsigned tex_frame;     /* dernière image où la texture a servi */
	Job *tnext, *tprev;     /* textures, de la plus récemment utilisée à la plus ancienne */
	size_t bytes;           /* taille nominale (largeur x hauteur x 4) : unité des budgets */
	unsigned used;          /* dernière génération de planification où il était utile */
	unsigned vis_gen;       /* dernière génération où il était à l'écran */
	double key;             /* priorité (plus petit = plus urgent) */
	Job *hnext, *dnext;
	Job *pnext, *pprev;     /* chaînage des jobs prêts d'une page */
};

/* hyperlien d'une page : zone (espace de la page), adresse, destination résolue pour un lien interne */
typedef struct {
	fz_rect r;
	char *uri;
	int page;               /* page de destination (lien interne), -1 pour un lien externe */
	float x, y;             /* point visé dans la page de destination (NAN si non précisé) */
} PLink;

typedef struct {
	fz_rect bounds;         /* limites de la page (pt), sans la rotation utilisateur */
	fz_irect pbox;          /* boîte en pixels au zoom courant */
	double top, left;       /* position dans le contenu (px) */
	int pw, ph;
	fz_display_list *list;
	int lstate;
	unsigned lused;
	fz_cookie lcookie;
	fz_rect lbounds;        /* limites réelles mesurées au chargement de la page */
	int bounds_differ;
	int urgent;             /* page visible (à analyser avant les autres) */
	size_t lbytes;          /* mémoire de la display list */
	fz_stext_page *stext;   /* texte de la page (sélection), extrait à la demande depuis la display list */
	int sstate;
	int row;                /* rangée (une page, ou deux côte à côte) */
	size_t sbytes;          /* mémoire du texte extrait */
	PLink *links;           /* hyperliens, lus avec la première analyse de la page */
	int nlinks, links_done;
	fz_quad *fq;            /* résultats de la recherche (Ctrl+F) sur cette page */
	int *fmark;             /* numéro du résultat de chaque quadrilatère */
	int nfq, nfhits;
	unsigned fgen;          /* génération de recherche à laquelle correspondent ces résultats */
	Job *ready;
} Page;

typedef struct { int first, n; double top, h; } Row;

/* ligne du panneau des propriétés : libellé / valeur, intertitre, dimensions d'un groupe de pages */
enum { PL_KV, PL_HEAD, PL_SIZE, PL_SIZE_CUR };
typedef struct { char label[64]; char value[700]; int kind; } PropLine;

/* propriétés du document (Ctrl+D) : clés MuPDF et libellés, dans l'ordre d'affichage */
enum { INFO_FORMAT, INFO_ENCRYPTION, INFO_TITLE, INFO_AUTHOR, INFO_SUBJECT, INFO_KEYWORDS,
	INFO_CREATOR, INFO_PRODUCER, INFO_CREATED, INFO_MODIFIED, NINFO };
static const char *const info_keys[NINFO] = {
	FZ_META_FORMAT, FZ_META_ENCRYPTION, FZ_META_INFO_TITLE, FZ_META_INFO_AUTHOR, FZ_META_INFO_SUBJECT,
	FZ_META_INFO_KEYWORDS, FZ_META_INFO_CREATOR, FZ_META_INFO_PRODUCER, FZ_META_INFO_CREATIONDATE,
	FZ_META_INFO_MODIFICATIONDATE,
};

struct Tab {
	fz_document *doc;                  /* utilisé par le thread principal et le chargeur 0 */
	fz_document *ldoc[MAX_LOADERS];    /* instances supplémentaires pour les autres chargeurs */
	int ldoc_tried[MAX_LOADERS];
	char *password;
	char *path, *name;
	int need_password;
	int exact_level;                   /* niveau rendu tel quel (page entière, 100 %…) hors grille */
	size_t list_bytes;
	Page *pages;
	int npages;
	double max_page_dim;
	Job *htab[HASH_SIZE];
	int njobs;
	size_t tex_bytes;                  /* tuiles calculées, en taille nominale (budget d'anticipation) */
	int level, min_level, max_level;
	double scale;
	int rot;
	double sx, sy, cw, ch;
	int maxpw;
	int fit_mode;
	/* mode d'affichage : une ou deux pages par rangée, page de garde seule, continu ou rangée par rangée */
	int two_up, cover, continuous;
	Row *rows;
	int nrows, cur_row;
	int *lq, *lq_old, nlq, nlq_old, lq_pos;
	unsigned last_gen;
	int needs_relayout;
	int synced_vw, synced_vh;
	float synced_dpi;
	char label[200];
	int label_w, label_px;
	int thumb_want;                    /* miniature de la page 1 à faire dès que sa display list est prête */
	int home;                          /* onglet « Accueil » (fichiers récents), sans document */
	char *info[NINFO];                 /* propriétés du document (lues à l'ouverture), NULL si absentes */
	long long file_size, file_mtime;
	PropLine *xprops;                  /* propriétés techniques : analysées à la première ouverture du panneau */
	int nxprops, xprops_cap, xscanned;
	struct { int page; fz_point pt; } back[32];   /* positions avant les liens suivis (Alt+←) */
	int nback;
};

/* Miniature pour l'historique : une copie de la display list de la page 1, rendue par un
   chargeur libre. Indépendante de l'onglet : fermer celui-ci ne l'annule pas. */
typedef struct ThumbJob {
	char *path;
	fz_display_list *list;
	fz_rect bounds;
	fz_buffer *png;
	int w, h;
	struct ThumbJob *next;
} ThumbJob;

typedef struct { Job **v; int n, cap; } JobVec;

/* ---------- état global ---------- */

static fz_context *ctx;
static fz_locks_context fzlocks;
static lire_mutex fzmu[FZ_LOCK_MAX];

static lire_mutex mu;
static lire_cond cv_work, cv_load, cv_idle;
static lire_thread th_loader[MAX_LOADERS], th_workers[MAX_WORKERS];
static fz_context *wctx[MAX_WORKERS], *lctx[MAX_LOADERS];
static int nworkers, nloaders;
static int quit, paused;
static int nrunning, loader_busy[MAX_LOADERS], loader_page[MAX_LOADERS], resched;
static Tab *loader_tab[MAX_LOADERS];
static Job *running[MAX_WORKERS];
static size_t tex_budget = (size_t)384 << 20;   /* tuiles calculées gardées (onglet actif), en taille nominale */
static size_t gpu_budget = (size_t)160 << 20;   /* textures envoyées à la carte graphique, en taille nominale */
static size_t gpu_budget_fixed;                 /* imposé par LIRE_GPU_MB (tests) */
static size_t list_budget = (size_t)512 << 20;  /* mémoire des pages analysées (onglet actif) */
static JobVec wq, wq_next;
static int wq_pos;
static Job *done_head;
static unsigned gen;

/* onglets */
static Tab **tabs;
static int ntabs, tabs_cap, active = -1;
static Tab *T;                     /* onglet affiché (NULL si aucun) */
static char *closed_paths[MAX_CLOSED];
static int nclosed;
static float tab_scroll;
static int ensure_tab_visible;

/* fenêtre et vue */
static int win_w = 800, win_h = 600, bar_h = 34;
static int vw = 800, vh = 566;
static float dpi = 96, ui = 1;
static int gap = 10, sbw = 14;
static int view_dirty, need_schedule, dirty = 1;
static int wheel_zoom;
static int view_default = VIEW_CONTINUOUS;   /* mode d'affichage des prochains fichiers ouverts */
static size_t tex_total;            /* tuiles calculées de tous les onglets, taille nominale */
static size_t pk_total;             /* mémoire réellement occupée par ces tuiles (compressées) */
static size_t gpu_bytes, gpu_real;  /* textures : taille nominale (budget) et réelle */
static Job *lru_head, *lru_tail;
static unsigned frame_id;
static double promo_deadline;       /* fin de la tranche d'envoi de textures de l'image en cours */
static int promo_count, promo_more, promo_force;
static long st_wait_render, st_wait_tex, st_promos;   /* mesures : tuiles visibles en attente de rendu / de texture */

/* interaction */
static int drag, drag_btn, mx0, my0, mx, my;
static double drag_off;
static int input_mode;
static char input_buf[256];
static int show_help;
static int show_props;              /* panneau « Propriétés du document » (Ctrl+D) */
static Tab *props_tab;
static double props_scroll;
static char toast[300];
static double toast_until;
static int hover = HIT_NONE;
enum { SBH_NONE, SBH_VTHUMB, SBH_VTRACK, SBH_HTHUMB, SBH_HTRACK };
static int sb_hover;               /* survol des barres de défilement : SBH_* */
static int sb_hover_y;             /* position du curseur sur la barre verticale (infobulle de page) */
static double hover_since;

static void history_thumb_ready(const char *path, fz_buffer *png, int w, int h);   /* page d'accueil (plus bas) */
static void history_touch(Tab *t);

/* ---------- utilitaires ---------- */

static double clampd(double v, double a, double b) { return v < a ? a : v > b ? b : v; }
static int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }
static int has_doc(void) { return T && T->doc && T->npages > 0 && !T->need_password; }
static int on_home(void) { return !T || T->home; }   /* page d'accueil : aucun onglet, ou onglet « Accueil » */

static void lock_fz(void *u, int l) { (void)u; mutex_lock(&fzmu[l]); }
static void unlock_fz(void *u, int l) { (void)u; mutex_unlock(&fzmu[l]); }

static void jv_push(JobVec *a, Job *j)
{
	if (a->n == a->cap) {
		a->cap = a->cap ? a->cap * 2 : 256;
		a->v = realloc(a->v, a->cap * sizeof *a->v);
	}
	a->v[a->n++] = j;
}

static void set_toast(const char *msg)
{
	snprintf(toast, sizeof toast, "%s", msg);
	toast_until = platform_time() + 1.8;
	dirty = 1;
}

static double level_scale(int L) { return exp2((double)L / LPO); }
static int floor_div(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
static int grid_floor(int L) { return floor_div(L, GRID) * GRID; }
static int grid_ceil(int L) { return -grid_floor(-L); }

/* Niveau auquel on calcule les tuiles pour afficher le niveau L : le niveau de la
   grille juste au-dessus (affiché réduit de 0 à 21 %, donc net), sauf pour un
   niveau « exact » (page entière, 100 %, zoom sur une zone) rendu tel quel. */
static int render_level(Tab *t, int L)
{
	int R;
	if (L == t->exact_level) return L;
	R = grid_ceil(L);
	return R > t->max_level ? L : R;
}
static fz_matrix view_ctm(int r, double s) { return fz_concat(fz_rotate((float)r), fz_scale((float)s, (float)s)); }
static fz_irect page_pbox(Page *p, int r, double s) { return fz_round_rect(fz_transform_rect(p->bounds, view_ctm(r, s))); }
static fz_rect rotated_bounds(Page *p, int r) { return fz_transform_rect(p->bounds, fz_rotate((float)r)); }

static const char *base_name(const char *p)
{
	const char *b = p, *s;
	for (s = p; *s; s++)
		if (*s == '/' || *s == '\\') b = s + 1;
	return b;
}

static int same_path(const char *a, const char *b)
{
	for (; *a && *b; a++, b++) {
		int ca = *a == '\\' ? '/' : tolower((unsigned char)*a);
		int cb = *b == '\\' ? '/' : tolower((unsigned char)*b);
		if (ca != cb) return 0;
	}
	return *a == *b;
}

/* ---------- table de hachage des tuiles d'un onglet (thread principal uniquement) ---------- */

static unsigned hkey(int p, int l, int x, int y)
{
	unsigned h = (unsigned)p * 2654435761u ^ (unsigned)l * 40503u ^ (unsigned)x * 73856093u ^ (unsigned)y * 19349663u;
	h ^= h >> 15;
	return h & (HASH_SIZE - 1);
}

static Job *hfind(Tab *t, int p, int l, int x, int y)
{
	Job *j;
	for (j = t->htab[hkey(p, l, x, y)]; j; j = j->hnext)
		if (j->page == p && j->level == l && j->tx == x && j->ty == y)
			return j;
	return NULL;
}

static void hremove(Job *j)
{
	Tab *t = j->tab;
	Job **pp = &t->htab[hkey(j->page, j->level, j->tx, j->ty)];
	while (*pp && *pp != j) pp = &(*pp)->hnext;
	if (*pp) *pp = j->hnext;
	j->hnext = NULL;
	t->njobs--;
}

static Job *hget(Tab *t, int p, int l, int x, int y)
{
	Job *j = hfind(t, p, l, x, y);
	unsigned h;
	if (j) return j;
	j = calloc(1, sizeof *j);
	j->tab = t;
	j->page = p; j->level = l; j->tx = x; j->ty = y;
	j->state = J_IDLE;
	h = hkey(p, l, x, y);
	j->hnext = t->htab[h];
	t->htab[h] = j;
	t->njobs++;
	return j;
}

static void ready_add(Page *p, Job *j)
{
	j->pprev = NULL;
	j->pnext = p->ready;
	if (p->ready) p->ready->pprev = j;
	p->ready = j;
}

static void ready_remove(Page *p, Job *j)
{
	if (j->pprev) j->pprev->pnext = j->pnext; else if (p->ready == j) p->ready = j->pnext;
	if (j->pnext) j->pnext->pprev = j->pprev;
	j->pnext = j->pprev = NULL;
}

/* Libère un job qui n'est ni en file, ni en cours, ni en attente d'envoi. */
/* ---------- textures : seulement pour ce qui est (presque) à l'écran ---------- */

static int drawable(const Job *j) { return j->tex != NULL || j->fmt == PK_FLAT; }
static size_t tex_real_bytes(const Job *j) { return j->fmt == PK_GRAY || j->fmt == PK_GRAY_RAW ? j->bytes / 4 : j->bytes; }

static void lru_unlink(Job *j)
{
	if (j->tprev) j->tprev->tnext = j->tnext; else lru_head = j->tnext;
	if (j->tnext) j->tnext->tprev = j->tprev; else lru_tail = j->tprev;
	j->tnext = j->tprev = NULL;
}

static void lru_front(Job *j)
{
	j->tprev = NULL;
	j->tnext = lru_head;
	if (lru_head) lru_head->tprev = j; else lru_tail = j;
	lru_head = j;
}

/* la texture vient de servir (ou doit rester prête) */
static void tex_touch(Job *j)
{
	j->tex_frame = frame_id;
	if (lru_head != j) { lru_unlink(j); lru_front(j); }
}

/* rend la texture à la carte graphique ; la tuile reste en mémoire, compressée */
static void demote(Job *j)
{
	if (!j->tex) return;
	gfx_tex_free(j->tex);
	j->tex = NULL;
	lru_unlink(j);
	gpu_bytes -= j->bytes;
	gpu_real -= tex_real_bytes(j);
}

/* Libère un job qui n'est ni en file, ni en cours, ni en attente d'enregistrement. */
static void job_free(Job *j)
{
	Tab *t = j->tab;
	hremove(j);
	demote(j);
	if (j->state == J_READY) {
		ready_remove(&t->pages[j->page], j);
		t->tex_bytes -= j->bytes;
		tex_total -= j->bytes;
		pk_total -= j->pk_bytes;
	}
	free(j->pk);
	free(j);
}

/* boîte de la page en pixels au niveau L */
static fz_irect level_pbox(Tab *t, Page *p, int L)
{
	return L == t->level ? p->pbox : page_pbox(p, t->rot, level_scale(L));
}

static Job *get_tile(Tab *t, int i, int L, int tx, int ty)
{
	Job *j = hget(t, i, L, tx, ty);
	if (j->scale == 0) {
		Page *p = &t->pages[i];
		double s = level_scale(L);
		fz_irect pb = level_pbox(t, p, L);
		j->scale = s;
		j->ctm = view_ctm(t->rot, s);
		j->rect.x0 = pb.x0 + tx * TILE;
		j->rect.y0 = pb.y0 + ty * TILE;
		j->rect.x1 = j->rect.x0 + TILE < pb.x1 ? j->rect.x0 + TILE : pb.x1;
		j->rect.y1 = j->rect.y0 + TILE < pb.y1 ? j->rect.y0 + TILE : pb.y1;
		if (j->rect.x1 <= j->rect.x0 || j->rect.y1 <= j->rect.y0) j->state = J_FAILED;
	}
	return j;
}

static Job *get_preview(Tab *t, int i)
{
	Job *j = hget(t, i, PREVIEW_LEVEL, 0, 0);
	if (j->scale == 0) {
		Page *p = &t->pages[i];
		fz_rect r = rotated_bounds(p, t->rot);
		double w = r.x1 - r.x0, h = r.y1 - r.y0;
		int lim = PREVIEW_MAX < gfx_max_texture() ? PREVIEW_MAX : gfx_max_texture();
		double s = fmin(lim / fmax(w, 1), lim / fmax(h, 1));
		j->scale = s;
		j->ctm = view_ctm(t->rot, s);
		j->rect = page_pbox(p, t->rot, s);
		if (j->rect.x1 - j->rect.x0 > lim) j->rect.x1 = j->rect.x0 + lim;
		if (j->rect.y1 - j->rect.y0 > lim) j->rect.y1 = j->rect.y0 + lim;
		if (j->rect.x1 <= j->rect.x0 || j->rect.y1 <= j->rect.y0) j->state = J_FAILED;
	}
	return j;
}

/* ---------- threads de travail ---------- */

static fz_pixmap *render_job(fz_context *c, Job *j, fz_display_list *list)
{
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	fz_var(pix);
	fz_var(dev);
	fz_try(c) {
		pix = fz_new_pixmap_with_bbox(c, fz_device_bgr(c), j->rect, NULL, 1);
		fz_clear_pixmap_with_value(c, pix, 0xff);
		dev = fz_new_draw_device(c, fz_identity, pix);
		fz_run_display_list(c, list, dev, j->ctm, fz_rect_from_irect(j->rect), &j->cookie);
		fz_close_device(c, dev);
	}
	fz_always(c)
		fz_drop_device(c, dev);
	fz_catch(c) {
		fz_drop_pixmap(c, pix);
		pix = NULL;
	}
	return pix;
}

/* ---------- compression des tuiles ----------
   Un plan est fait de traits sur fond blanc : presque toutes les tuiles sont en niveaux
   de gris, beaucoup sont entièrement blanches, et le reste contient de longues plages
   unies. Format : suite de blocs [type 1 octet][longueur 3 octets][données] ;
   type 0 = « longueur » éléments recopiés tels quels, type 1 = un élément répété
   « longueur » fois. Élément = 1 octet (gris) ou 4 octets (couleur BGRA).
   Seules les plages d'au moins 8 octets sont cherchées, mot par mot : la compression
   coûte une fraction du temps de rendu, la décompression n'est que memcpy / memset. */

typedef struct { unsigned char *data; size_t n; int fmt; unsigned flat; } Packed;

#define RLE_MAX 0xffffff

static size_t rle_block(unsigned char *d, size_t o, int type, size_t len)
{
	d[o] = (unsigned char)type;
	d[o + 1] = (unsigned char)len;
	d[o + 2] = (unsigned char)(len >> 8);
	d[o + 3] = (unsigned char)(len >> 16);
	return o + 4;
}

/* gris : renvoie la taille compressée, 0 si elle dépasserait cap (n <= RLE_MAX) */
static size_t rle8(const unsigned char *s, size_t n, unsigned char *d, size_t cap)
{
	size_t i = 0, o = 0, lit = 0;   /* lit : début des octets pas encore écrits */
	while (i + 8 <= n) {
		uint64_t w;
		memcpy(&w, s + i, 8);
		if (w != ((w << 8) | (w >> 56))) { i += 8; continue; }   /* les 8 octets ne sont pas identiques */
		{
			unsigned char v = s[i];
			size_t a = i, e = i + 8;
			while (a > lit && s[a - 1] == v) a--;
			while (e + 8 <= n) {
				uint64_t x;
				memcpy(&x, s + e, 8);
				if (x != w) break;
				e += 8;
			}
			while (e < n && s[e] == v) e++;
			if (a > lit) {
				if (o + 4 + (a - lit) > cap) return 0;
				o = rle_block(d, o, 0, a - lit);
				memcpy(d + o, s + lit, a - lit);
				o += a - lit;
			}
			if (o + 5 > cap) return 0;
			o = rle_block(d, o, 1, e - a);
			d[o++] = v;
			i = lit = e;
		}
	}
	if (lit < n) {
		if (o + 4 + (n - lit) > cap) return 0;
		o = rle_block(d, o, 0, n - lit);
		memcpy(d + o, s + lit, n - lit);
		o += n - lit;
	}
	return o;
}

static int unrle8(const unsigned char *s, size_t n, unsigned char *d, size_t dn)
{
	size_t i = 0, o = 0;
	while (i + 4 <= n) {
		int type = s[i];
		size_t len = s[i + 1] | (size_t)s[i + 2] << 8 | (size_t)s[i + 3] << 16;
		i += 4;
		if (o + len > dn) return 0;
		if (type == 0) {
			if (i + len > n) return 0;
			memcpy(d + o, s + i, len);
			i += len;
		} else {
			if (i >= n) return 0;
			memset(d + o, s[i++], len);
		}
		o += len;
	}
	return i == n && o == dn;
}

/* couleur : plages d'au moins 4 pixels identiques */
static size_t rle32(const uint32_t *s, size_t n, unsigned char *d, size_t cap)
{
	size_t i = 0, o = 0, lit = 0;
	while (i + 4 <= n) {
		uint32_t v = s[i];
		size_t e;
		if (s[i + 1] != v || s[i + 2] != v || s[i + 3] != v) { i++; continue; }
		e = i + 4;
		while (e < n && s[e] == v) e++;
		if (i > lit) {
			if (o + 4 + (i - lit) * 4 > cap) return 0;
			o = rle_block(d, o, 0, i - lit);
			memcpy(d + o, s + lit, (i - lit) * 4);
			o += (i - lit) * 4;
		}
		if (o + 8 > cap) return 0;
		o = rle_block(d, o, 1, e - i);
		memcpy(d + o, &v, 4);
		o += 4;
		i = lit = e;
	}
	if (lit < n) {
		if (o + 4 + (n - lit) * 4 > cap) return 0;
		o = rle_block(d, o, 0, n - lit);
		memcpy(d + o, s + lit, (n - lit) * 4);
		o += (n - lit) * 4;
	}
	return o;
}

static int unrle32(const unsigned char *s, size_t n, uint32_t *d, size_t dn)
{
	size_t i = 0, o = 0, k;
	while (i + 4 <= n) {
		int type = s[i];
		size_t len = s[i + 1] | (size_t)s[i + 2] << 8 | (size_t)s[i + 3] << 16;
		i += 4;
		if (o + len > dn) return 0;
		if (type == 0) {
			if (i + len * 4 > n) return 0;
			memcpy(d + o, s + i, len * 4);
			i += len * 4;
		} else {
			uint32_t v;
			if (i + 4 > n) return 0;
			memcpy(&v, s + i, 4);
			i += 4;
			for (k = 0; k < len; k++) d[o + k] = v;
		}
		o += len;
	}
	return i == n && o == dn;
}

/* Une ligne BGRA -> plan gris (octet B), en notant au passage si un pixel n'est pas
   gris (ng, 16 bits de poids faible) ou diffère du premier pixel de la tuile (nu). */
static void gray_row(const unsigned char *row, unsigned char *gd, int w, uint32_t first, uint32_t *ng, uint32_t *nu)
{
	int x = 0;
	uint32_t g = 0, u = 0;
#ifdef __SSE2__
	__m128i f = _mm_set1_epi32((int)first), mask = _mm_set1_epi32(0xff), vg = _mm_setzero_si128(), vu = _mm_setzero_si128();
	uint32_t lanes[4];
	for (; x + 16 <= w; x += 16) {
		__m128i a = _mm_loadu_si128((const __m128i *)(row + x * 4));
		__m128i b = _mm_loadu_si128((const __m128i *)(row + x * 4 + 16));
		__m128i c = _mm_loadu_si128((const __m128i *)(row + x * 4 + 32));
		__m128i d = _mm_loadu_si128((const __m128i *)(row + x * 4 + 48));
		vg = _mm_or_si128(vg, _mm_or_si128(_mm_xor_si128(a, _mm_srli_epi32(a, 8)), _mm_xor_si128(b, _mm_srli_epi32(b, 8))));
		vg = _mm_or_si128(vg, _mm_or_si128(_mm_xor_si128(c, _mm_srli_epi32(c, 8)), _mm_xor_si128(d, _mm_srli_epi32(d, 8))));
		vu = _mm_or_si128(vu, _mm_or_si128(_mm_xor_si128(a, f), _mm_xor_si128(b, f)));
		vu = _mm_or_si128(vu, _mm_or_si128(_mm_xor_si128(c, f), _mm_xor_si128(d, f)));
		_mm_storeu_si128((__m128i *)(gd + x), _mm_packus_epi16(
			_mm_packs_epi32(_mm_and_si128(a, mask), _mm_and_si128(b, mask)),
			_mm_packs_epi32(_mm_and_si128(c, mask), _mm_and_si128(d, mask))));
	}
	_mm_storeu_si128((__m128i *)lanes, vg);
	g = lanes[0] | lanes[1] | lanes[2] | lanes[3];
	_mm_storeu_si128((__m128i *)lanes, vu);
	u = lanes[0] | lanes[1] | lanes[2] | lanes[3];
#endif
	for (; x < w; x++) {
		uint32_t v;
		memcpy(&v, row + x * 4, 4);
		g |= v ^ (v >> 8);
		u |= v ^ first;
		gd[x] = (unsigned char)v;
	}
	*ng |= g & 0xffff;
	*nu |= u;
}

typedef struct { unsigned char *g, *o; size_t cap; } PackScratch;   /* tampons de travail d'un thread de rendu */

/* (thread de rendu) compresse une tuile BGRA opaque fraîchement calculée ; 0 si mémoire insuffisante */
static int pack_pixmap(fz_context *c, fz_pixmap *pix, Packed *out, PackScratch *sc)
{
	int w = fz_pixmap_width(c, pix), h = fz_pixmap_height(c, pix), y;
	ptrdiff_t stride = fz_pixmap_stride(c, pix);
	const unsigned char *sp = fz_pixmap_samples(c, pix);
	size_t n = (size_t)w * h, m;
	uint32_t first, notgray = 0, notuni = 0;
	unsigned char *o;
	memset(out, 0, sizeof *out);
	if (w <= 0 || h <= 0 || n > RLE_MAX || fz_pixmap_components(c, pix) != 4) return 0;
	if (sc->cap < n) {
		free(sc->g); free(sc->o);
		sc->g = malloc(n); sc->o = malloc(n);
		sc->cap = sc->g && sc->o ? n : 0;
		if (!sc->cap) { free(sc->g); free(sc->o); sc->g = sc->o = NULL; return 0; }
	}
	memcpy(&first, sp, 4);
	/* niveaux de gris (B = V = R partout) ? unie ? — on extrait le plan gris au passage */
	for (y = 0; y < h && !notgray; y++)
		gray_row(sp + y * stride, sc->g + (size_t)y * w, w, first, &notgray, &notuni);
	if (!notgray && !notuni) {
		out->fmt = PK_FLAT;
		out->flat = 0xff000000u | (first & 0xffffff);
		return 1;
	}
	if (!notgray) {
		m = rle8(sc->g, n, sc->o, n);
		if (m && m < n) {
			out->data = malloc(m);
			if (!out->data) return 0;
			memcpy(out->data, sc->o, m);
			out->n = m;
			out->fmt = PK_GRAY;
		} else {
			out->data = malloc(n);
			if (!out->data) return 0;
			memcpy(out->data, sc->g, n);
			out->n = n;
			out->fmt = PK_GRAY_RAW;
		}
		return 1;
	}
	/* couleur : pixels BGRA contigus, puis plages de pixels identiques */
	{
		uint32_t *px = malloc(n * 4);
		int uni = 1;
		if (!px) return 0;
		for (y = 0; y < h; y++) memcpy(px + (size_t)y * w, sp + y * stride, (size_t)w * 4);
		for (m = 1; m < n && uni; m++) if (px[m] != first) uni = 0;
		if (uni) {
			free(px);
			out->fmt = PK_FLAT;
			out->flat = 0xff000000u | (first & 0xffffff);
			return 1;
		}
		o = malloc(n * 4);
		m = o ? rle32(px, n, o, n * 4) : 0;
		if (m) {
			unsigned char *sh = realloc(o, m);
			free(px);
			out->data = sh ? sh : o;
			out->n = m;
			out->fmt = PK_COLOR;
		} else {
			free(o);
			out->data = (unsigned char *)px;
			out->n = n * 4;
			out->fmt = PK_COLOR_RAW;
		}
	}
	return 1;
}

/* (thread principal) crée la texture d'une tuile calculée. force : sans limite de temps.
   Renvoie 1 si la tuile peut être dessinée. */
static int promote(Job *j, int force)
{
	static unsigned char *buf;
	static size_t cap;
	int w = j->rect.x1 - j->rect.x0, h = j->rect.y1 - j->rect.y0, gray;
	size_t n = (size_t)w * h;
	const unsigned char *src;
	if (j->tex) { tex_touch(j); return 1; }
	if (j->fmt == PK_FLAT) return 1;
	if (j->notex || !j->pk) return 0;
	/* tranche de temps par image, pour ne jamais bloquer l'interface (au moins une texture par image) */
	if (!force && promo_force <= 0 && promo_count > 0 && platform_time() > promo_deadline) { promo_more = 1; return 0; }
	gray = j->fmt == PK_GRAY || j->fmt == PK_GRAY_RAW;
	src = j->pk;
	if (j->fmt == PK_GRAY || j->fmt == PK_COLOR) {
		size_t need = gray ? n : n * 4;
		if (cap < need) { cap = need; free(buf); buf = malloc(cap); }
		if (!buf) { cap = 0; j->notex = 1; return 0; }
		if (!(gray ? unrle8(j->pk, j->pk_bytes, buf, n) : unrle32(j->pk, j->pk_bytes, (uint32_t *)buf, n))) { j->notex = 1; return 0; }
		src = buf;
	}
	j->tex = gray ? gfx_tex_create_gray(w, h, src) : gfx_tex_create(w, h, src, w * 4);
	promo_count++;
	st_promos++;
	if (!j->tex) { j->notex = 1; return 0; }
	lru_front(j);
	j->tex_frame = frame_id;
	gpu_bytes += j->bytes;
	gpu_real += tex_real_bytes(j);
	return 1;
}

/* Budget de textures : ce qu'il faut pour l'écran, sa couronne et la zone visible aux
   deux crans de zoom voisins (voir warm_textures), plus une marge. Il dépend donc de la
   taille de la fenêtre, pas de la mémoire du PC. */
static void gpu_budget_update(void)
{
	double tw = (double)vw / TILE, th = (double)vh / TILE;
	double n = (tw + 4) * (th + 4) + 2.6 * (tw + 2) * (th + 2);
	if (gpu_budget_fixed) { gpu_budget = gpu_budget_fixed; return; }
	gpu_budget = (size_t)(clampd(n * 1.25, 96, 768) * TILE_BYTES);
}

/* fin d'image : au-delà du budget, on rend les textures les plus anciennes (jamais celles de l'image) */
static void gpu_trim(void)
{
	gpu_budget_update();
	while (gpu_bytes > gpu_budget && lru_tail && lru_tail->tex_frame != frame_id) demote(lru_tail);
}

static PackScratch pscratch[MAX_WORKERS];

static void worker_main(void *arg)
{
	int id = (int)(intptr_t)arg;
	fz_context *c = wctx[id];
	mutex_lock(&mu);
	while (!quit) {
		Job *j = NULL;
		Page *p;
		fz_display_list *list;
		fz_pixmap *pix;
		Packed pk;
		int wake = 0, ok = 0;
		if (!paused)
			while (wq_pos < wq.n) {
				Job *k = wq.v[wq_pos++];
				if (k->state == J_QUEUED) { j = k; break; }
			}
		if (!j) { cond_wait(&cv_work, &mu); continue; }
		p = &j->tab->pages[j->page];
		if (p->lstate != L_READY || !p->list) { j->state = J_IDLE; resched = 1; continue; }
		list = fz_keep_display_list(c, p->list);
		j->state = J_RUNNING;
		memset(&j->cookie, 0, sizeof j->cookie);
		running[id] = j;
		nrunning++;
		mutex_unlock(&mu);

		pix = render_job(c, j, list);
		fz_drop_display_list(c, list);
		/* compressée tout de suite : l'image brute (1 Mo) ne vit que le temps du rendu */
		memset(&pk, 0, sizeof pk);
		if (pix && !j->cookie.abort) ok = pack_pixmap(c, pix, &pk, &pscratch[id]);
		fz_drop_pixmap(c, pix);

		mutex_lock(&mu);
		running[id] = NULL;
		nrunning--;
		if (j->dropped) {
			free(pk.data);
			free(j);
		} else if (j->cookie.abort) {
			free(pk.data);
			j->state = J_IDLE;
			resched = 1; wake = 1;
		} else if (!ok) {
			j->state = J_FAILED;
			wake = 1;
		} else {
			j->pk = pk.data;
			j->pk_bytes = pk.n;
			j->fmt = pk.fmt;
			j->flat = pk.flat;
			j->state = J_DONE;
			j->dnext = done_head;
			done_head = j;
			wake = 1;
		}
		cond_broadcast(&cv_idle);
		if (wake) {
			mutex_unlock(&mu);
			platform_wake();
			mutex_lock(&mu);
		}
	}
	mutex_unlock(&mu);
}

#ifdef LIRE_STOCK_MUPDF
/* MuPDF sans les correctifs de Lire (banc de test sur la version système) : estimation */
static size_t fz_display_list_memory(fz_context *c, fz_display_list *l) { (void)c; return l ? (size_t)8 << 20 : 0; }
#endif

/* Hyperliens de la page : copiés hors de MuPDF ; les liens internes sont résolus ici
   (le thread principal ne touche pas au document pendant que les chargeurs travaillent). */
static void load_links(fz_context *c, fz_document *d, fz_page *page, PLink **out, int *nout)
{
	fz_link *links = NULL, *l;
	PLink *v = NULL;
	int n = 0, cap = 0;
	fz_var(links);
	fz_var(v);
	fz_var(n);
	fz_var(cap);
	fz_try(c) {
		links = fz_load_links(c, page);
		for (l = links; l; l = l->next) {
			PLink k;
			if (!l->uri || !l->uri[0] || fz_is_empty_rect(l->rect)) continue;
			k.r = l->rect;
			k.page = -1;
			k.x = k.y = NAN;
			if (!fz_is_external_link(c, l->uri)) {
				fz_link_dest dest = fz_resolve_link_dest(c, d, l->uri);
				k.page = fz_page_number_from_location(c, d, dest.loc);
				if (k.page < 0) continue;   /* destination introuvable */
				if (dest.type == FZ_LINK_DEST_XYZ || dest.type == FZ_LINK_DEST_FIT_R ||
						dest.type == FZ_LINK_DEST_FIT_H || dest.type == FZ_LINK_DEST_FIT_BH ||
						dest.type == FZ_LINK_DEST_FIT_V || dest.type == FZ_LINK_DEST_FIT_BV) {
					k.x = dest.x;
					k.y = dest.y;
				}
			}
			if (n == cap) {
				PLink *nv = realloc(v, (cap = cap ? cap * 2 : 8) * sizeof *v);
				if (!nv) break;
				v = nv;
			}
			k.uri = strdup(l->uri);
			if (!k.uri) break;
			v[n++] = k;
		}
	}
	fz_always(c)
		fz_drop_link(c, links);
	fz_catch(c) {
		/* liens illisibles : la page reste affichée, on garde ceux déjà lus */
	}
	*out = v;
	*nout = n;
}

static void free_links(Page *p)
{
	int k;
	for (k = 0; k < p->nlinks; k++) free(p->links[k].uri);
	free(p->links);
	p->links = NULL;
	p->nlinks = 0;
	p->links_done = 0;
}

static fz_display_list *build_list(fz_context *c, fz_document *d, int i, fz_cookie *cookie, fz_rect *bounds,
		PLink **links, int *nlinks)
{
	fz_page *page = NULL;
	fz_device *dev = NULL;
	fz_display_list *list = NULL;
	fz_var(page);
	fz_var(dev);
	fz_var(list);
	fz_try(c) {
		page = fz_load_page(c, d, i);
		*bounds = fz_bound_page(c, page);
		list = fz_new_display_list(c, *bounds);
		dev = fz_new_list_device(c, list);
		fz_run_page(c, page, dev, fz_identity, cookie);
		fz_close_device(c, dev);
		if (links) load_links(c, d, page, links, nlinks);
	}
	fz_always(c) {
		fz_drop_device(c, dev);
		fz_drop_page(c, page);
	}
	fz_catch(c) {
		fz_drop_display_list(c, list);
		list = NULL;
	}
	return list;
}

/* Autre instance du même fichier, pour analyser des pages en parallèle
   (un fz_document ne peut servir qu'à un thread à la fois). */
static fz_document *open_extra(fz_context *c, const char *path, const char *pw, int npages)
{
	fz_document *d = NULL;
	fz_var(d);
	fz_try(c) {
		d = fz_open_document(c, path);
		if (fz_needs_password(c, d) && !(pw && fz_authenticate_password(c, d, pw)))
			fz_throw(c, FZ_ERROR_GENERIC, "mot de passe");
		if (fz_count_pages(c, d) != npages)   /* fichier remplacé entre-temps */
			fz_throw(c, FZ_ERROR_GENERIC, "fichier modifie");
	}
	fz_catch(c) {
		fz_drop_document(c, d);
		d = NULL;
	}
	return d;
}

static int stext_from;   /* (sous mu) l'extraction du texte part de cette page (recherche) */

/* (sous mu) page dont le texte est à extraire (pages visibles, ou toutes pendant une recherche), -1 sinon */
static int queued_stext(Tab *t)
{
	int k, i;
	for (k = 0; k < t->npages; k++) {
		i = (stext_from + k) % t->npages;
		if (i >= 0 && t->pages[i].sstate == L_QUEUED) return i;
	}
	return -1;
}

/* (sous mu) prochaine page en attente d'analyse, sans la retirer de la file */
static ThumbJob *thumb_q, *thumb_done_q;   /* (sous mu) miniatures à faire / faites */
static fz_cookie thumb_cookie;              /* interrompt une miniature en cours (fin du programme) */

/* (sous mu) la page 1 d'un fichier qui attend sa miniature est analysée : on en confie
   une copie de la display list aux chargeurs */
static void thumb_enqueue(Tab *t)
{
	ThumbJob *j;
	if (!t->thumb_want || !t->pages || t->npages <= 0) return;
	if (t->pages[0].lstate == L_ERROR) { t->thumb_want = 0; return; }
	if (t->pages[0].lstate != L_READY || !t->pages[0].list) return;
	j = calloc(1, sizeof *j);
	if (!j) return;
	j->path = strdup(t->path);
	j->list = fz_keep_display_list(ctx, t->pages[0].list);
	j->bounds = t->pages[0].bounds;
	j->next = thumb_q;
	thumb_q = j;
	t->thumb_want = 0;
	cond_broadcast(&cv_load);
}

static int queued_page(Tab *t)
{
	int k;
	for (k = t->lq_pos; k < t->nlq; k++)
		if (t->lq[k] < t->npages && t->pages[t->lq[k]].lstate == L_QUEUED) return 1;
	return queued_stext(t) >= 0;
}

/* (sous mu) l'onglet affiché attend-il une page à l'écran ? */
static int urgent_pending(Tab *t)
{
	int k;
	if (!t || !t->doc || t->need_password || !t->pages) return 0;
	for (k = t->lq_pos; k < t->nlq; k++)
		if (t->lq[k] < t->npages && t->pages[t->lq[k]].lstate == L_QUEUED && t->pages[t->lq[k]].urgent) return 1;
	return 0;
}

/* (sous mu, relâché pendant le travail) extrait le texte d'une page depuis sa display list */
static void build_stext(int k, fz_context *c, Tab *t, int i)
{
	Page *p = &t->pages[i];
	fz_display_list *list;
	fz_stext_page *sp = NULL;
	if (p->lstate != L_READY || !p->list) { p->sstate = L_NONE; return; }
	p->sstate = L_BUILDING;
	list = fz_keep_display_list(c, p->list);
	loader_busy[k] = 1;
	loader_tab[k] = t;
	loader_page[k] = -1;
	mutex_unlock(&mu);
	fz_var(sp);
	fz_try(c) {
		fz_stext_options opts;
		fz_init_stext_options(c, &opts);
		sp = fz_new_stext_page_from_display_list(c, list, &opts);
	}
	fz_catch(c)
		sp = NULL;
	fz_drop_display_list(c, list);
	mutex_lock(&mu);
	loader_busy[k] = 0;
	loader_tab[k] = NULL;
	if (p->sstate == L_BUILDING) {
		p->stext = sp;
		p->sbytes = sp ? fz_pool_size(c, sp->pool) : 0;
		p->sstate = sp ? L_READY : L_ERROR;
	} else {
		fz_drop_stext_page(c, sp);   /* annulé entre-temps */
	}
	resched = 1;
	cond_broadcast(&cv_idle);
}

static int any_loader_busy(void)
{
	int k;
	for (k = 0; k < nloaders; k++)
		if (loader_busy[k]) return 1;
	return 0;
}

/* (sous mu, relâché pendant le travail) miniature de la page 1, depuis sa display list.
   Rendue en niveaux de gris si la page l'est (PNG et texture 3 fois plus petits). */
static void build_thumb(fz_context *c)
{
	ThumbJob *j = thumb_q;
	fz_pixmap *pix = NULL, *gray = NULL;
	fz_device *dev = NULL;
	fz_buffer *png = NULL;
	fz_rect b = j->bounds;
	thumb_q = j->next;
	mutex_unlock(&mu);
	fz_var(pix);
	fz_var(gray);
	fz_var(dev);
	fz_var(png);
	fz_try(c) {
		double s = THUMB_PX / fmax(b.x1 - b.x0, b.y1 - b.y0);
		fz_matrix m = fz_scale((float)s, (float)s);
		fz_irect bb = fz_round_rect(fz_transform_rect(b, m));
		unsigned char *sp;
		size_t i, n;
		int isgray = 1;
		pix = fz_new_pixmap_with_bbox(c, fz_device_rgb(c), bb, NULL, 0);
		fz_clear_pixmap_with_value(c, pix, 0xff);
		dev = fz_new_draw_device(c, fz_identity, pix);
		fz_run_display_list(c, j->list, dev, m, fz_rect_from_irect(bb), &thumb_cookie);
		fz_close_device(c, dev);
		if (!thumb_cookie.abort) {
			j->w = fz_pixmap_width(c, pix);
			j->h = fz_pixmap_height(c, pix);
			sp = fz_pixmap_samples(c, pix);
			n = (size_t)j->w * j->h;
			for (i = 0; i < n && isgray; i++)
				if (sp[i * 3] != sp[i * 3 + 1] || sp[i * 3] != sp[i * 3 + 2]) isgray = 0;
			if (isgray) {
				unsigned char *gp;
				gray = fz_new_pixmap_with_bbox(c, fz_device_gray(c), bb, NULL, 0);
				gp = fz_pixmap_samples(c, gray);
				for (i = 0; i < n; i++) gp[i] = sp[i * 3];
			}
			png = fz_new_buffer_from_pixmap_as_png(c, gray ? gray : pix, fz_default_color_params);
		}
	}
	fz_always(c) {
		fz_drop_device(c, dev);
		fz_drop_pixmap(c, pix);
		fz_drop_pixmap(c, gray);
		fz_drop_display_list(c, j->list);
		j->list = NULL;
	}
	fz_catch(c) {
		fz_drop_buffer(c, png);
		png = NULL;
	}
	mutex_lock(&mu);
	j->png = png;
	j->next = thumb_done_q;
	thumb_done_q = j;
	resched = 1;
}

static void loader_main(void *arg)
{
	int k = (int)(intptr_t)arg;
	fz_context *c = lctx[k];
	mutex_lock(&mu);
	while (!quit) {
		Tab *t = T;
		int i = -1;
		Page *p;
		fz_display_list *list;
		fz_document *d;
		fz_rect lb;
		PLink *pl;
		int nl, want_links;
		/* miniature pour la page d'accueil : quand l'onglet affiché n'attend rien d'urgent */
		if (!paused && thumb_q && !urgent_pending(t)) {
			build_thumb(c);
			mutex_unlock(&mu);
			platform_wake();
			mutex_lock(&mu);
			continue;
		}
		if (paused || !t || !t->doc || t->need_password || !t->pages || !queued_page(t)) {
			cond_wait(&cv_load, &mu);
			continue;
		}
		/* texte d'une page visible (sélection) : avant l'analyse des pages lointaines */
		{
			int nx = -1, si;
			while (t->lq_pos < t->nlq && !(t->lq[t->lq_pos] < t->npages && t->pages[t->lq[t->lq_pos]].lstate == L_QUEUED))
				t->lq_pos++;
			if (t->lq_pos < t->nlq) nx = t->lq[t->lq_pos];
			if ((nx < 0 || !t->pages[nx].urgent) && (si = queued_stext(t)) >= 0) {
				build_stext(k, c, t, si);
				mutex_unlock(&mu);
				platform_wake();
				mutex_lock(&mu);
				continue;
			}

			if (nx < 0) { cond_wait(&cv_load, &mu); continue; }
		}
		d = k == 0 ? t->doc : t->ldoc[k];
		if (!d) {
			char *path, *pw;
			int n;
			if (t->ldoc_tried[k]) { cond_wait(&cv_load, &mu); continue; }
			/* première fois que ce chargeur travaille pour cet onglet : il ouvre sa propre instance */
			t->ldoc_tried[k] = 1;
			loader_busy[k] = 1;
			loader_tab[k] = t;
			loader_page[k] = -1;
			path = t->path;
			pw = t->password;
			n = t->npages;
			mutex_unlock(&mu);
			d = open_extra(c, path, pw, n);
			mutex_lock(&mu);
			t->ldoc[k] = d;          /* l'onglet ne peut pas disparaître pendant ce temps (quiesce attend) */
			loader_busy[k] = 0;
			loader_tab[k] = NULL;
			cond_broadcast(&cv_idle);
			continue;
		}
		while (t->lq_pos < t->nlq) {
			int q = t->lq[t->lq_pos++];
			if (q < t->npages && t->pages[q].lstate == L_QUEUED) { i = q; break; }
		}
		if (i < 0) continue;
		p = &t->pages[i];
		p->lstate = L_BUILDING;
		memset(&p->lcookie, 0, sizeof p->lcookie);
		loader_busy[k] = 1;
		loader_page[k] = i;
		loader_tab[k] = t;
		lb = p->bounds;
		want_links = !p->links_done;
		nl = 0;
		pl = NULL;
		mutex_unlock(&mu);
		list = build_list(c, d, i, &p->lcookie, &lb, want_links ? &pl : NULL, &nl);

		mutex_lock(&mu);
		if (list && !p->lcookie.abort && !fz_is_empty_rect(lb) &&
				(fabsf(lb.x0 - p->bounds.x0) > 0.5f || fabsf(lb.y0 - p->bounds.y0) > 0.5f ||
				 fabsf(lb.x1 - p->bounds.x1) > 0.5f || fabsf(lb.y1 - p->bounds.y1) > 0.5f)) {
			p->lbounds = lb;
			p->bounds_differ = 1;
		}
		loader_busy[k] = 0;
		loader_page[k] = -1;
		loader_tab[k] = NULL;
		if (want_links && list && !p->lcookie.abort && !p->links_done) {
			p->links = pl;
			p->nlinks = nl;
			p->links_done = 1;
			pl = NULL;
		}
		if (pl) {
			int q;
			for (q = 0; q < nl; q++) free(pl[q].uri);
			free(pl);
		}
		if (p->lcookie.abort) {
			fz_drop_display_list(c, list);
			p->lstate = L_NONE;
		} else if (list) {
			p->list = list;
			p->lbytes = fz_display_list_memory(c, list);
			t->list_bytes += p->lbytes;
			p->lstate = L_READY;
		} else {
			p->lstate = L_ERROR;
		}
		resched = 1;
		cond_broadcast(&cv_idle);
		mutex_unlock(&mu);
		platform_wake();
		mutex_lock(&mu);
	}
	mutex_unlock(&mu);
}

/* libère le texte extrait d'une page (pas pendant son extraction) */
static void drop_stext(Page *p)
{
	if (p->sstate == L_BUILDING) { p->sstate = L_NONE; return; }   /* le chargeur le jettera */
	fz_drop_stext_page(ctx, p->stext);
	p->stext = NULL;
	p->sstate = L_NONE;
}

/* (sous mu) libère la display list d'une page */
static void drop_list(Tab *t, Page *p)
{
	fz_drop_display_list(ctx, p->list);
	p->list = NULL;
	t->list_bytes -= p->lbytes;
	p->lbytes = 0;
	p->lstate = L_NONE;
}

/* (sous mu) vide la file du chargeur d'un onglet */
static void clear_lq(Tab *t)
{
	int k;
	for (k = 0; k < t->nlq; k++) {
		Page *p = &t->pages[t->lq[k]];
		if (p->lstate == L_QUEUED) p->lstate = L_NONE;
	}
	t->nlq = t->lq_pos = 0;
}

/* (sous mu) vide la file des tuiles */
static void clear_wq(void)
{
	int k;
	for (k = wq_pos; k < wq.n; k++)
		if (wq.v[k]->state == J_QUEUED) wq.v[k]->state = J_IDLE;
	wq.n = wq_pos = 0;
}

/* Arrête tout rendu en cours et attend que les threads soient au repos. */
static void quiesce(void)
{
	int k;
	mutex_lock(&mu);
	paused = 1;
	clear_wq();
	if (T && T->lq) clear_lq(T);
	for (k = 0; k < nworkers; k++)
		if (running[k]) running[k]->cookie.abort = 1;
	for (k = 0; k < nloaders; k++)
		if (loader_tab[k] && loader_page[k] >= 0) loader_tab[k]->pages[loader_page[k]].lcookie.abort = 1;
	while (nrunning > 0 || any_loader_busy())
		cond_wait(&cv_idle, &mu);
	mutex_unlock(&mu);
}

static void resume(void)
{
	mutex_lock(&mu);
	paused = 0;
	cond_broadcast(&cv_work);
	cond_broadcast(&cv_load);
	mutex_unlock(&mu);
}

/* Onglet qui passe en arrière-plan : on arrête son travail sans attendre. */
static void stop_tab_work(Tab *t)
{
	int k;
	mutex_lock(&mu);
	clear_wq();
	if (t->lq) clear_lq(t);
	for (k = 0; k < nworkers; k++)
		if (running[k] && running[k]->tab == t) running[k]->cookie.abort = 1;
	for (k = 0; k < nloaders; k++)
		if (loader_tab[k] == t && loader_page[k] >= 0) t->pages[loader_page[k]].lcookie.abort = 1;
	mutex_unlock(&mu);
}

/* Onglet en arrière-plan : on ne garde que ce qui était à l'écran (retour instantané). */
static void trim_tab(Tab *t)
{
	int h, i;
	mutex_lock(&mu);
	for (h = 0; h < HASH_SIZE; h++) {
		Job *j = t->htab[h];
		while (j) {
			Job *next = j->hnext;
			if (j->vis_gen != t->last_gen && (j->state == J_READY || j->state == J_IDLE || j->state == J_FAILED))
				job_free(j);
			j = next;
		}
	}
	for (i = 0; i < t->npages; i++) {
		Page *p = &t->pages[i];
		if (p->lstate == L_READY && !(p->lused == t->last_gen && p->urgent)) drop_list(t, p);
		if (!(p->lused == t->last_gen && p->urgent)) drop_stext(p);
	}
	mutex_unlock(&mu);
}

/* Vide le cache de tuiles d'un onglet (rotation, fermeture, rechargement). */
static void flush_jobs(Tab *t)
{
	int h, i;
	mutex_lock(&mu);
	clear_wq();
	for (h = 0; h < HASH_SIZE; h++) {
		Job *j = t->htab[h];
		while (j) {
			Job *next = j->hnext;
			if (j->state == J_RUNNING || j->state == J_DONE) {
				j->dropped = 1;
				j->cookie.abort = 1;
			} else {
				demote(j);
				if (j->state == J_READY) { tex_total -= j->bytes; pk_total -= j->pk_bytes; }
				free(j->pk);
				free(j);
			}
			j = next;
		}
		t->htab[h] = NULL;
	}
	t->njobs = 0;
	t->tex_bytes = 0;
	for (i = 0; i < t->npages; i++) t->pages[i].ready = NULL;
	mutex_unlock(&mu);
}

/* Libère le document d'un onglet (threads arrêtés au préalable par quiesce). */
static void free_info(Tab *t)
{
	int k;
	for (k = 0; k < NINFO; k++) { free(t->info[k]); t->info[k] = NULL; }
	free(t->xprops);
	t->xprops = NULL;
	t->nxprops = t->xprops_cap = t->xscanned = 0;
}

/* Propriétés du document, lues une fois à l'ouverture (fil principal : t->doc est libre à ce moment) */
static void read_info(Tab *t)
{
	char buf[1024];
	int k;
	free_info(t);
	for (k = 0; k < NINFO; k++) {
		int n = -1;
		fz_try(ctx) n = fz_lookup_metadata(ctx, t->doc, info_keys[k], buf, sizeof buf);
		fz_catch(ctx) n = -1;
		if (n > 0 && buf[0]) {
			char *q = buf + strlen(buf);
			while (q > buf && (unsigned char)q[-1] <= ' ') *--q = 0;   /* espaces de fin */
			if (buf[0] && !(k == INFO_ENCRYPTION && !strcmp(buf, "None"))) t->info[k] = strdup(buf);
		}
	}
	if (!platform_file_info(t->path, &t->file_size, &t->file_mtime)) t->file_size = -1;
}

static void tab_clear(Tab *t)
{
	int i;
	flush_jobs(t);
	for (i = 0; i < t->npages; i++) {
		fz_drop_display_list(ctx, t->pages[i].list);
		fz_drop_stext_page(ctx, t->pages[i].stext);
		free_links(&t->pages[i]);
		free(t->pages[i].fq);
		free(t->pages[i].fmark);
	}
	free(t->pages);
	t->pages = NULL;
	t->npages = 0;
	free(t->rows);
	t->rows = NULL;
	t->nrows = 0;
	t->list_bytes = 0;
	free(t->lq); free(t->lq_old);
	t->lq = t->lq_old = NULL;
	t->nlq = t->nlq_old = t->lq_pos = 0;
	for (i = 1; i < MAX_LOADERS; i++) {
		fz_drop_document(ctx, t->ldoc[i]);
		t->ldoc[i] = NULL;
		t->ldoc_tried[i] = 0;
	}
	fz_drop_document(ctx, t->doc);
	t->doc = NULL;
	if (t->password) {
		memset(t->password, 0, strlen(t->password));
		free(t->password);
		t->password = NULL;
	}
	t->need_password = 0;
	free_info(t);
}

static void tab_free(Tab *t)
{
	tab_clear(t);
	free(t->path);
	free(t->name);
	free(t);
}

/* ---------- mise en page et vue (onglet actif) ---------- */

/* deux pages côte à côte ? (sans objet pour un document d'une seule page) */
static int spread(Tab *t) { return t->two_up && t->npages > 1; }

/* Répartit les pages en rangées : une par rangée, ou deux (la page de garde restant seule). */
static void build_rows(Tab *t)
{
	int i = 0, r = 0, k;
	while (i < t->npages) {
		int n = (spread(t) && !(t->cover && i == 0) && i + 1 < t->npages) ? 2 : 1;
		t->rows[r].first = i;
		t->rows[r].n = n;
		for (k = 0; k < n; k++) t->pages[i + k].row = r;
		i += n;
		r++;
	}
	t->nrows = r;
	t->cur_row = clampi(t->cur_row, 0, r > 0 ? r - 1 : 0);
}

/* rangées présentes dans le contenu : toutes en continu, sinon seulement la rangée courante */
static void shown_rows(Tab *t, int *r0, int *r1)
{
	if (t->continuous) { *r0 = 0; *r1 = t->nrows - 1; }
	else *r0 = *r1 = t->cur_row;
}

static void layout(void)
{
	Tab *t = T;
	fz_matrix m = view_ctm(t->rot, t->scale);
	int i, r, r0, r1, half = 0, y = gap, two = spread(t);
	for (i = 0; i < t->npages; i++) {
		Page *p = &t->pages[i];
		p->pbox = fz_round_rect(fz_transform_rect(p->bounds, m));
		p->pw = p->pbox.x1 - p->pbox.x0;
		p->ph = p->pbox.y1 - p->pbox.y0;
		if (p->pw < 1) p->pw = 1;
		if (p->ph < 1) p->ph = 1;
	}
	shown_rows(t, &r0, &r1);
	for (r = r0; r <= r1; r++)
		for (i = t->rows[r].first; i < t->rows[r].first + t->rows[r].n; i++)
			if (t->pages[i].pw > half) half = t->pages[i].pw;
	t->maxpw = half;
	for (r = r0; r <= r1; r++) {
		Row *row = &t->rows[r];
		int h = 0, k;
		for (k = 0; k < row->n; k++)
			if (t->pages[row->first + k].ph > h) h = t->pages[row->first + k].ph;
		row->top = y;
		row->h = h;
		for (k = 0; k < row->n; k++) {
			Page *p = &t->pages[row->first + k];
			p->top = y + (h - p->ph) / 2;
			if (!two) p->left = gap + (half - p->pw) / 2;
			else {
				/* les pages s'appuient sur la reliure, au milieu ; une page seule va à gauche,
				   sauf la page de garde, à droite comme la couverture d'un livre */
				int right = row->n == 2 ? k == 1 : (t->cover && row->first == 0);
				p->left = right ? gap + half + gap : gap + half - p->pw;
			}
		}
		y += h + gap;
	}
	t->cw = (two ? 2.0 * half + gap : half) + 2.0 * gap;
	t->ch = y;
}

static void clamp_scroll(void)
{
	Tab *t = T;
	if (t->cw <= vw) t->sx = -floor((vw - t->cw) / 2); else t->sx = clampd(t->sx, 0, t->cw - vw);
	if (t->ch <= vh) t->sy = -floor((vh - t->ch) / 2); else t->sy = clampd(t->sy, 0, t->ch - vh);
}

static void compute_level_limits(void)
{
	Tab *t = T;
	double s100 = dpi / 72.0;
	double smin = fmax(1e-3, 24.0 / fmax(t->max_page_dim, 1));
	double smax = fmin(64 * s100, 4.0e6 / fmax(t->max_page_dim, 1));
	t->min_level = (int)ceil(LPO * log2(smin));
	t->max_level = (int)floor(LPO * log2(smax));
	if (t->max_level < t->min_level) t->max_level = t->min_level;
}

static void set_level(int L)
{
	T->level = clampi(L, T->min_level, T->max_level);
	T->scale = level_scale(T->level);
	layout();
	view_dirty = dirty = 1;
}

/* rangée affichée à la hauteur y du contenu */
static int row_at_y(double y)
{
	int lo, hi;
	if (!T->continuous) return T->cur_row;
	lo = 0; hi = T->nrows - 1;
	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;
		if (T->rows[mid].top - gap / 2.0 <= y) lo = mid; else hi = mid - 1;
	}
	return lo;
}

/* page au point (x, y) du contenu (dans une rangée de deux pages : la plus proche) */
static int page_at(double x, double y)
{
	Row *row = &T->rows[row_at_y(y)];
	if (row->n == 2 && x >= T->pages[row->first + 1].left - gap / 2.0) return row->first + 1;
	return row->first;
}

static void visible_range(int *first, int *last)
{
	Row *rw = T->rows;
	int i = row_at_y(T->sy), k;
	if (T->continuous) {
		if (rw[i].top + rw[i].h <= T->sy && i < T->nrows - 1) i++;
		k = i;
		while (k + 1 < T->nrows && rw[k + 1].top < T->sy + vh) k++;
	} else k = i;
	*first = rw[i].first;
	*last = rw[k].first + rw[k].n - 1;
}

/* Page courante : la première de la rangée au centre de l'écran ; si l'on est assez
   zoomé pour ne plus voir la double page entière, celle qui est sous le centre. */
static int current_page(void)
{
	if (!has_doc()) return 0;
	if (T->cw > vw) return page_at(T->sx + vw / 2.0, T->sy + vh / 2.0);
	return T->rows[row_at_y(T->sy + vh / 2.0)].first;
}

/* en mode rangée par rangée : affiche la rangée de la page i */
static void show_row_of(int i)
{
	Tab *t = T;
	if (!t->continuous && t->cur_row != t->pages[i].row) {
		t->cur_row = t->pages[i].row;
		layout();
	}
}

/* Zoom au niveau L en gardant fixe le point du document situé sous (x, y). */
static void zoom_at(int L, double x, double y)
{
	Tab *t = T;
	int i;
	Page *p;
	double ux, uy;
	if (!has_doc()) return;
	i = page_at(t->sx + x, t->sy + y);
	p = &t->pages[i];
	ux = (x + t->sx - p->left + p->pbox.x0) / t->scale;
	uy = (y + t->sy - p->top + p->pbox.y0) / t->scale;
	set_level(L);
	t->sx = p->left - p->pbox.x0 + ux * t->scale - x;
	t->sy = p->top - p->pbox.y0 + uy * t->scale - y;
	clamp_scroll();
}

static void center_on_page(int i)
{
	Tab *t = T;
	Page *p = &t->pages[i];
	Row *row;
	show_row_of(i);
	row = &t->rows[p->row];
	if (row->h + 2 * gap <= vh) t->sy = row->top + row->h / 2.0 - vh / 2.0;
	else t->sy = row->top - gap;
	if (p->pw + 2 * gap <= vw) t->sx = p->left + p->pw / 2.0 - vw / 2.0;
	clamp_scroll();
	view_dirty = dirty = 1;
}

static void apply_fit(int mode, int i, int keep_position)
{
	Tab *t = T;
	Page *p;
	fz_rect r;
	double w, h, s, margin = 2.0 * gap;
	if (!has_doc()) return;
	t->fit_mode = mode;
	if (mode == FIT_NONE) return;
	i = clampi(i, 0, t->npages - 1);
	p = &t->pages[i];
	if (!t->continuous) t->cur_row = p->row;   /* la mise en page suit (set_level) */
	{
		/* on ajuste la rangée : la page, ou la double page (même zoom pour une page de garde seule) */
		Row *row = &t->rows[p->row];
		int k;
		w = h = 1;
		for (k = 0; k < row->n; k++) {
			r = rotated_bounds(&t->pages[row->first + k], t->rot);
			w = fmax(w, r.x1 - r.x0);
			h = fmax(h, r.y1 - r.y0);
		}
		if (spread(t)) { w *= 2; margin = 3.0 * gap; }
	}
	if (mode == FIT_PAGE) {
		s = fmin((vw - margin) / w, (vh - 2.0 * gap) / h);
		set_level((int)floor(LPO * log2(fmax(s, 1e-6))));
		t->exact_level = t->level;
		center_on_page(i);
	} else {
		s = (vw - margin - sbw) / w;
		if (keep_position) {
			zoom_at((int)floor(LPO * log2(fmax(s, 1e-6))), vw / 2.0, vh / 2.0);
		} else {
			set_level((int)floor(LPO * log2(fmax(s, 1e-6))));
			t->sy = t->rows[p->row].top - gap;
		}
		t->exact_level = t->level;
		t->sx = spread(t) ? t->cw / 2.0 - vw / 2.0 : p->left + p->pw / 2.0 - vw / 2.0;
		clamp_scroll();
	}
	view_dirty = dirty = 1;
}

static void goto_page(int i)
{
	if (!has_doc()) return;
	i = clampi(i, 0, T->npages - 1);
	if (T->fit_mode != FIT_NONE) apply_fit(T->fit_mode, i, 0);
	else center_on_page(i);
}

/* rangée précédente / suivante (une page, ou une double page) */
static void goto_row(int r)
{
	if (has_doc()) goto_page(T->rows[clampi(r, 0, T->nrows - 1)].first);
}

/* Défilement vertical. En mode « page par page », arrivé au bout de la rangée, on
   passe à la suivante (en haut) ou à la précédente (en bas), comme dans Acrobat. */
static void scroll_y(double dy)
{
	Tab *t = T;
	double before = t->sy;
	int r;
	t->sy += dy;
	clamp_scroll();
	view_dirty = 1;
	if (t->continuous || dy == 0 || fabs(t->sy - before) > 0.5) return;
	r = t->cur_row + (dy > 0 ? 1 : -1);
	if (r < 0 || r >= t->nrows) return;
	goto_row(r);
	t->sy = dy > 0 ? -1e12 : 1e12;
	clamp_scroll();
}

/* Zoom par crans (molette, +/-) : on se cale sur la grille des niveaux de rendu,
   pour que chaque cran tombe sur des tuiles déjà calculées ou anticipées.
   Un défilement fractionnaire (pavé tactile) zoome librement. */
static void zoom_step(double steps, double x, double y)
{
	int L, n;
	if (!has_doc()) return;
	T->fit_mode = FIT_NONE;
	L = T->level;
	n = (int)lround(steps);
	if (n != 0 && fabs(steps - n) < 1e-3)
		L = n > 0 ? grid_floor(L) + n * GRID : grid_ceil(L) + n * GRID;
	else
		L = (int)lround(L + steps * GRID);
	zoom_at(L, x, y);
}

/* Remet la vue d'un onglet en accord avec la fenêtre (taille / DPI changés pendant qu'il était caché). */
static void sync_view(void)
{
	Tab *t = T;
	int force = 0;
	if (!has_doc()) return;
	if (t->needs_relayout) {
		flush_jobs(t);
		t->needs_relayout = 0;
		force = 1;
	}
	if (force || t->synced_vw != vw || t->synced_vh != vh || t->synced_dpi != dpi) {
		int cur = current_page();
		double cx = t->sx + t->synced_vw / 2.0, cy = t->sy + t->synced_vh / 2.0;
		compute_level_limits();
		layout();
		if (t->fit_mode != FIT_NONE) apply_fit(t->fit_mode, cur, t->fit_mode == FIT_WIDTH);
		else {
			t->sx = cx - vw / 2.0;
			t->sy = cy - vh / 2.0;
			clamp_scroll();
		}
	}
	t->synced_vw = vw;
	t->synced_vh = vh;
	t->synced_dpi = dpi;
	view_dirty = dirty = 1;
}

/* ---------- sélection de texte ---------- */

#define MAX_SELQ 8192
static Tab *sel_tab;
static int sel_on, sel_page, sel_moved, sel_dirty, hover_text;
static fz_point sel_a, sel_b;
static fz_quad selq[MAX_SELQ];
static int nselq;

static void clear_selection(void)
{
	if (sel_on) dirty = 1;
	sel_on = 0;
	sel_tab = NULL;
	nselq = 0;
}

/* point de la vue (x, y) -> page sous le curseur et point dans l'espace de la page (sans rotation) */
static int view_to_page(double x, double y, int *page, fz_point *pt, int clamp)
{
	Tab *t = T;
	Page *p;
	double X, Y, u, v;
	int i;
	if (!has_doc()) return 0;
	i = clamp && sel_on ? sel_page : page_at(t->sx + x, t->sy + y);
	if (i < 0 || i >= t->npages) return 0;
	p = &t->pages[i];
	if (!t->continuous && p->row != t->cur_row) return 0;
	X = p->left - floor(t->sx);
	Y = p->top - floor(t->sy);
	u = x - X;
	v = y - Y;
	if (!clamp && (u < 0 || v < 0 || u >= p->pw || v >= p->ph)) return 0;
	u = clampd(u, 0, p->pw);
	v = clampd(v, 0, p->ph);
	*pt = fz_transform_point(fz_make_point((float)(u + p->pbox.x0), (float)(v + p->pbox.y0)),
			fz_invert_matrix(view_ctm(t->rot, t->scale)));
	*page = i;
	return 1;
}

/* ligne de texte sous le point (espace page), NULL sinon */
static fz_stext_line *line_at(fz_stext_block *b, fz_point pt)
{
	float m = 0.5f;
	for (; b; b = b->next) {
		if (pt.x < b->bbox.x0 - m || pt.x > b->bbox.x1 + m || pt.y < b->bbox.y0 - m || pt.y > b->bbox.y1 + m) continue;
		if (b->type == FZ_STEXT_BLOCK_TEXT) {
			fz_stext_line *l;
			for (l = b->u.t.first_line; l; l = l->next)
				if (pt.x >= l->bbox.x0 - m && pt.x <= l->bbox.x1 + m && pt.y >= l->bbox.y0 - m && pt.y <= l->bbox.y1 + m)
					return l;
		} else if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down) {
			fz_stext_line *l = line_at(b->u.s.down->first_block, pt);
			if (l) return l;
		}
	}
	return NULL;
}

static int text_at_blocks(fz_stext_block *b, fz_point pt) { return line_at(b, pt) != NULL; }

/* Ramène le point sur l'axe de la ligne de texte qu'il touche : MuPDF considère qu'un point
   situé dans la moitié basse d'une ligne est « après » elle, ce qui rendait la sélection vide
   quand on cliquait un peu bas sur un texte. */
static fz_point snap_to_line(fz_stext_page *sp, fz_point pt)
{
	fz_stext_line *l = sp ? line_at(sp->first_block, pt) : NULL;
	if (l) {
		fz_point c = fz_make_point((l->bbox.x0 + l->bbox.x1) / 2, (l->bbox.y0 + l->bbox.y1) / 2);
		float d = (pt.x - c.x) * l->dir.x + (pt.y - c.y) * l->dir.y;
		pt = fz_make_point(c.x + l->dir.x * d, c.y + l->dir.y * d);
	}
	return pt;
}

static int text_at(double x, double y)
{
	fz_point pt;
	int i;
	Page *p;
	if (!view_to_page(x, y, &i, &pt, 0)) return 0;
	p = &T->pages[i];
	return p->sstate == L_READY && p->stext && text_at_blocks(p->stext->first_block, pt);
}

/* ---------- hyperliens ---------- */

static Tab *link_tab;                 /* lien sous le curseur (onglet, page, indice), page -1 si aucun */
static int link_pg = -1, link_ix;
static Tab *press_tab;                /* lien sous le clic gauche en cours, suivi si la souris n'a pas bougé */
static int press_pg = -1, press_ix;

static PLink *get_link(Tab *t, int pg, int ix)
{
	Page *p;
	if (!t || t != T || !has_doc() || pg < 0 || pg >= t->npages) return NULL;
	p = &t->pages[pg];
	return p->links_done && ix >= 0 && ix < p->nlinks ? &p->links[ix] : NULL;
}

/* lien au point (x, y) de la vue : 1 et (page, indice) si trouvé */
static int link_at(double x, double y, int *pg, int *ix)
{
	fz_point pt;
	int i, k;
	Page *p;
	if (!view_to_page(x, y, &i, &pt, 0)) return 0;
	p = &T->pages[i];
	if (!p->links_done) return 0;
	for (k = p->nlinks - 1; k >= 0; k--) {   /* le dernier dessiné est au-dessus */
		fz_rect r = p->links[k].r;
		if (pt.x >= r.x0 && pt.x < r.x1 && pt.y >= r.y0 && pt.y < r.y1) {
			*pg = i;
			*ix = k;
			return 1;
		}
	}
	return 0;
}

/* point du document au point (x, y) de la vue */
static void view_point(double x, double y, int *page, fz_point *pt)
{
	Tab *t = T;
	int i = page_at(t->sx + x, t->sy + y);
	Page *p = &t->pages[i];
	double u = clampd(x + t->sx - p->left, 0, p->pw), v = clampd(y + t->sy - p->top, 0, p->ph);
	*pt = fz_transform_point(fz_make_point((float)(u + p->pbox.x0), (float)(v + p->pbox.y0)),
			fz_invert_matrix(view_ctm(t->rot, t->scale)));
	*page = i;
}

/* Affiche la page i en plaçant le point pt (espace de la page, coordonnées NAN ignorées)
   à la fraction fy de la hauteur de la vue. */
static void goto_point(int i, fz_point pt, double fy)
{
	Tab *t = T;
	Page *p;
	fz_point q;
	i = clampi(i, 0, t->npages - 1);
	goto_page(i);
	p = &t->pages[i];
	if (isnan(pt.x) && isnan(pt.y)) return;
	q = fz_transform_point(fz_make_point(isnan(pt.x) ? p->bounds.x0 : pt.x, isnan(pt.y) ? p->bounds.y0 : pt.y),
			view_ctm(t->rot, t->scale));
	if (!isnan(pt.y) || t->rot % 180) t->sy = p->top + q.y - p->pbox.y0 - (fy > 0 ? fy * vh : gap);
	if (t->cw > vw && (!isnan(pt.x) || t->rot % 180)) t->sx = p->left + q.x - p->pbox.x0 - (fy > 0 ? vw / 2.0 : gap);
	clamp_scroll();
	view_dirty = dirty = 1;
}

static int starts_with_ci(const char *s, const char *pre)
{
	for (; *pre; s++, pre++)
		if (tolower((unsigned char)*s) != *pre) return 0;
	return 1;
}

static void follow_link(PLink *l)
{
	char msg[300];
	if (l->page >= 0) {
		int pg;
		fz_point here;
		Tab *t = T;
		view_point(vw / 2.0, vh / 2.0, &pg, &here);
		if (t->nback == (int)(sizeof t->back / sizeof t->back[0])) {
			memmove(t->back, t->back + 1, sizeof t->back - sizeof t->back[0]);
			t->nback--;
		}
		t->back[t->nback].page = pg;
		t->back[t->nback].pt = here;
		t->nback++;
		clear_selection();
		goto_point(l->page, fz_make_point(l->x, l->y), 0);
		snprintf(msg, sizeof msg, "Page %d  \xc2\xb7  Alt+\xe2\x86\x90 pour revenir", l->page + 1);
		set_toast(msg);
		return;
	}
	/* lien externe : seulement le web et le courrier (pas de programme ni de fichier lancé depuis un PDF) */
	if (starts_with_ci(l->uri, "http://") || starts_with_ci(l->uri, "https://") ||
			starts_with_ci(l->uri, "mailto:") || starts_with_ci(l->uri, "www.")) {
		char url[2100];
		snprintf(url, sizeof url, "%s%s", starts_with_ci(l->uri, "www.") ? "http://" : "", l->uri);
		platform_open_url(url);
		snprintf(msg, sizeof msg, "Ouverture dans le navigateur : %.200s", l->uri);
	} else {
		snprintf(msg, sizeof msg, "Lien non ouvert (type non pris en charge) : %.200s", l->uri);
	}
	set_toast(msg);
}

/* revient à la position d'avant le dernier lien suivi */
static void go_back(void)
{
	Tab *t = T;
	if (!has_doc()) return;
	if (t->nback == 0) { set_toast("Aucun lien suivi \xc3\xa0 annuler"); return; }
	t->nback--;
	goto_point(t->back[t->nback].page, t->back[t->nback].pt, 0.5);
}

static void update_selection(void)
{
	Page *p;
	nselq = 0;
	if (!sel_on || sel_tab != T || !has_doc() || sel_page >= T->npages) return;
	p = &T->pages[sel_page];
	if (p->sstate != L_READY || !p->stext) return;
	fz_try(ctx)
		nselq = fz_highlight_selection(ctx, p->stext, snap_to_line(p->stext, sel_a), snap_to_line(p->stext, sel_b), selq, MAX_SELQ);
	fz_catch(ctx)
		nselq = 0;
	dirty = 1;
}

/* double-clic : le mot sous le curseur (triple : la ligne) */
static void select_unit(int x, int y, int mode)
{
	fz_point pt, a, b;
	int i;
	Page *p;
	if (!view_to_page(x, y, &i, &pt, 0)) return;
	p = &T->pages[i];
	if (p->sstate != L_READY || !p->stext || !text_at_blocks(p->stext->first_block, pt)) return;
	a = b = pt;
	fz_try(ctx)
		fz_snap_selection(ctx, p->stext, &a, &b, mode);
	fz_catch(ctx)
		return;
	sel_on = 1;
	sel_tab = T;
	sel_page = i;
	sel_a = a;
	sel_b = b;
	sel_moved = 1;
	update_selection();
}

static void copy_selection(void)
{
	Page *p;
	char *txt = NULL;
	if (sel_dirty) { sel_dirty = 0; update_selection(); }
	if (!sel_on || sel_tab != T || !has_doc() || nselq == 0) return;
	p = &T->pages[sel_page];
	if (!p->stext) return;
	fz_var(txt);
	fz_try(ctx) {
		txt = fz_copy_selection(ctx, p->stext, snap_to_line(p->stext, sel_a), snap_to_line(p->stext, sel_b), 1);
		if (txt && txt[0]) {
			char msg[64];
			int n = 0;
			const char *q;
			platform_set_clipboard(txt);
			for (q = txt; *q; q++) if ((*q & 0xc0) != 0x80) n++;
			snprintf(msg, sizeof msg, "Texte copi\xc3\xa9 (%d caract\xc3\xa8re%s)", n, n > 1 ? "s" : "");
			set_toast(msg);
		}
	}
	fz_always(ctx)
		fz_free(ctx, txt);
	fz_catch(ctx) {}
}

static void select_all(void)
{
	Page *p;
	int i;
	if (!has_doc()) return;
	i = current_page();
	p = &T->pages[i];
	if (p->sstate != L_READY || !p->stext) { set_toast("Texte de la page en cours d'analyse\xe2\x80\xa6"); return; }
	sel_on = 1;
	sel_tab = T;
	sel_page = i;
	sel_a = fz_make_point(p->stext->mediabox.x0, p->stext->mediabox.y0);
	sel_b = fz_make_point(p->stext->mediabox.x1, p->stext->mediabox.y1);
	update_selection();
	if (nselq == 0) set_toast("Aucun texte s\xc3\xa9lectionnable sur cette page");
}

/* ---------- recherche de texte (Ctrl+F) ---------- */

/* La recherche porte sur tout le document : le texte de chaque page est extrait en
   tâche de fond (depuis sa display list) et cherché sur le thread principal, quelques
   pages par image pour rester fluide. Insensible à la casse et aux accents. */
static Tab *find_tab;              /* onglet où des résultats sont affichés */
static char find_q[256];           /* texte cherché (UTF-8), gardé après fermeture de la barre */
static unsigned find_gen = 1;
static int find_page = -1, find_hit = -1;   /* résultat courant */
static int find_want;              /* +1 / -1 : aller au résultat suivant / précédent dès qu'il est connu */
static int find_cur, find_anchor;  /* champ de saisie : curseur et autre bout de la sélection (octets de find_q) */
static int find_view;              /* premier octet affiché du champ (texte plus long que le champ) */
static float find_tx;              /* abscisse (vue) où commencerait le texte du champ, octet 0 */
static int find_px;                /* taille du texte du champ */
static double find_due;            /* frappe en cours : recherche lancée un peu après */
static int find_more;              /* des pages sont prêtes à être cherchées à l'image suivante */
static float fbar_x0, fbar_y0, fbar_x1, fbar_y1, fbar_btn, fbtn_x[3];   /* barre de recherche (vue) */
static float fbar_fx0, fbar_fx1;   /* champ de saisie (vue) */
static int find_hover;             /* bouton survolé : 1 précédent, 2 suivant, 3 fermer */

/* 0 hors de la barre de recherche, 4 dans la barre, 5 dans le champ, 1..3 sur un bouton */
static int find_bar_hit(int x, int y)
{
	int k;
	if (input_mode != INPUT_FIND || x < fbar_x0 || x >= fbar_x1 || y < fbar_y0 || y >= fbar_y1) return 0;
	for (k = 0; k < 3; k++)
		if (x >= fbtn_x[k] && x < fbtn_x[k] + fbar_btn) return k + 1;
	if (x >= fbar_fx0 && x < fbar_fx1) return 5;
	return 4;
}

static int auto_active(void);

static int find_active(void) { return find_tab && find_tab == T && find_q[0] && has_doc(); }

static void find_reset_results(Tab *t)
{
	int i;
	if (!t || !t->pages) return;
	for (i = 0; i < t->npages; i++) {
		Page *p = &t->pages[i];
		free(p->fq);
		free(p->fmark);
		p->fq = NULL;
		p->fmark = NULL;
		p->nfq = p->nfhits = 0;
		p->fgen = 0;
	}
}

/* ferme la recherche (les surlignages disparaissent, le texte cherché est gardé) */
static void find_close(void)
{
	find_reset_results(find_tab);
	find_tab = NULL;
	find_page = find_hit = -1;
	find_want = 0;
	find_hover = 0;
	if (input_mode == INPUT_FIND) input_mode = INPUT_NONE;
	dirty = need_schedule = 1;
}

/* le texte cherché a changé : on repart de zéro (et l'on ira au premier résultat trouvé) */
static void find_fold_query(void);

static void find_restart(int delay)
{
	find_fold_query();
	find_gen++;
	if (find_gen == 0) find_gen = 1;
	find_tab = T;
	find_page = find_hit = -1;
	find_want = 1;
	find_due = platform_time() + (delay ? 0.18 : 0);
	dirty = need_schedule = 1;
}

static void find_open(void)
{
	if (!has_doc()) return;
	clear_selection();
	input_mode = INPUT_FIND;
	find_anchor = 0;                    /* le texte gardé est sélectionné : la frappe le remplace */
	find_cur = (int)strlen(find_q);
	if (find_q[0] && !find_active()) find_restart(0);
	dirty = 1;
}

/* ---- champ de saisie : curseur, sélection, édition (positions en octets de find_q) ---- */

static int utf8_prev(const char *s, int i)
{
	if (i > 0) i--;
	while (i > 0 && (s[i] & 0xc0) == 0x80) i--;
	return i;
}

static int utf8_next(const char *s, int i)
{
	if (s[i]) i++;
	while ((s[i] & 0xc0) == 0x80) i++;
	return i;
}

/* lettre ou chiffre (les caractères non ASCII comptent comme des lettres : é, Ø, µ…) */
static int find_word_char(int i)
{
	unsigned char c = (unsigned char)find_q[i];
	return c >= 0x80 || isalnum(c);
}

/* Ctrl+← : début du mot précédent ; Ctrl+→ : début du mot suivant */
static int find_word_left(int i)
{
	while (i > 0 && !find_word_char(utf8_prev(find_q, i))) i = utf8_prev(find_q, i);
	while (i > 0 && find_word_char(utf8_prev(find_q, i))) i = utf8_prev(find_q, i);
	return i;
}

static int find_word_right(int i)
{
	while (find_q[i] && find_word_char(i)) i = utf8_next(find_q, i);
	while (find_q[i] && !find_word_char(i)) i = utf8_next(find_q, i);
	return i;
}

/* déplace le curseur ; extend : la sélection s'étend jusqu'à lui (Maj) */
static void find_caret(int pos, int extend)
{
	find_cur = pos;
	if (!extend) find_anchor = pos;
	dirty = 1;
}

/* remplace la sélection (ou insère au curseur) par les len premiers octets de s ;
   ce qui ne tient pas est coupé sur un caractère entier. 1 si le texte a changé */
static int find_insert(const char *s, size_t len)
{
	int a = find_cur < find_anchor ? find_cur : find_anchor, b = find_cur < find_anchor ? find_anchor : find_cur;
	size_t n = strlen(find_q), room = sizeof find_q - 1 - (n - (size_t)(b - a));
	if (len > room) {
		len = room;
		while (len > 0 && (s[len] & 0xc0) == 0x80) len--;
	}
	if (a == b && len == 0) return 0;
	if (find_view > a) find_view = a;   /* reste au début d'un caractère */
	memmove(find_q + a + len, find_q + b, n - b + 1);
	memcpy(find_q + a, s, len);
	find_cur = find_anchor = a + (int)len;
	dirty = 1;
	return 1;
}

/* le texte a changé : nouvelle recherche, ou plus de surlignages si le champ est vide */
static void find_edited(void)
{
	if (find_q[0]) find_restart(1);
	else { find_reset_results(find_tab); find_page = find_hit = -1; dirty = 1; }
}

/* Recherche linéaire maison : la recherche de MuPDF devient quadratique sur les plans
   très chargés en cotes (plusieurs secondes pour une page A0). Le texte est replié
   (minuscules, sans accents, espaces fusionnés), puis parcouru une seule fois. */
static int fold_char(int c)
{
	uint32_t a, b;
	int k;
	if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
	/* é -> e : décomposition canonique quand le reste n'est qu'un accent */
	for (k = 0; k < 4 && ucdn_decompose((uint32_t)c, &a, &b) && ucdn_get_general_category(b) == UCDN_GENERAL_CATEGORY_MN; k++)
		c = (int)a;
	if (c >= 0xff01 && c <= 0xff5e) c -= 0xfee0;    /* ASCII pleine largeur */
	switch (c) {
	case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2212: return '-';
	case 0x2018: case 0x2019: case 0x2032: return '\'';
	case 0x201c: case 0x201d: return '"';
	case 0x2300: return 0xf8;                        /* signe diamètre -> ø */
	}
	if (ucdn_get_general_category((uint32_t)c) == UCDN_GENERAL_CATEGORY_ZS) return ' ';
	if (ucdn_get_general_category((uint32_t)c) == UCDN_GENERAL_CATEGORY_MN) return -1;   /* accent isolé : ignoré */
	return fz_tolower(c);
}

static int find_needle[256], find_nlen;

static void find_fold_query(void)
{
	const char *q = find_q;
	int c, f;
	find_nlen = 0;
	while (*q && find_nlen < (int)(sizeof find_needle / sizeof *find_needle)) {
		q += fz_chartorune(&c, q);
		f = fold_char(c);
		if (f < 0) continue;
		if (f == ' ' && (find_nlen == 0 || find_needle[find_nlen - 1] == ' ')) continue;
		find_needle[find_nlen++] = f;
	}
	while (find_nlen > 0 && find_needle[find_nlen - 1] == ' ') find_nlen--;
}

typedef struct { int *c; fz_stext_char **ch; fz_stext_line **ln; int n, cap; } Hay;

static void hay_push(Hay *h, int c, fz_stext_char *ch, fz_stext_line *ln)
{
	if (c < 0) return;
	if (c == ' ' && (h->n == 0 || h->c[h->n - 1] == ' ')) return;
	if (h->n == h->cap) {
		h->cap = h->cap ? h->cap * 2 : 4096;
		h->c = realloc(h->c, h->cap * sizeof *h->c);
		h->ch = realloc(h->ch, h->cap * sizeof *h->ch);
		h->ln = realloc(h->ln, h->cap * sizeof *h->ln);
	}
	h->c[h->n] = c;
	h->ch[h->n] = ch;
	h->ln[h->n] = ln;
	h->n++;
}

static void hay_blocks(Hay *h, fz_stext_block *b, int depth)
{
	for (; b; b = b->next) {
		if (b->type == FZ_STEXT_BLOCK_TEXT) {
			fz_stext_line *ln;
			for (ln = b->u.t.first_line; ln; ln = ln->next) {
				fz_stext_char *ch;
				for (ch = ln->first_char; ch; ch = ch->next)
					hay_push(h, fold_char(ch->c), ch, ln);
				hay_push(h, ' ', NULL, NULL);    /* fin de ligne = espace */
			}
		} else if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down && depth < 32) {
			hay_blocks(h, b->u.s.down->first_block, depth + 1);
		}
	}
}

static void find_search_page(Page *p)
{
	static Hay h;
	int i, k, cap = 0, n = 0, hits = 0, m = find_nlen;
	fz_quad *q = NULL;
	int *mk = NULL;
	free(p->fq);
	free(p->fmark);
	p->fq = NULL;
	p->fmark = NULL;
	p->nfq = p->nfhits = 0;
	if (m == 0 || !p->stext) return;
	h.n = 0;
	hay_blocks(&h, p->stext->first_block, 0);
	for (i = 0; i + m <= h.n; i++) {
		fz_stext_line *cur = NULL;
		if (h.c[i] != find_needle[0]) continue;
		for (k = 1; k < m && h.c[i + k] == find_needle[k]; k++) {}
		if (k < m) continue;
		/* un quadrilatère par ligne traversée, du premier au dernier caractère */
		for (k = i; k < i + m; k++) {
			fz_stext_char *ch = h.ch[k];
			if (!ch) continue;
			if (h.ln[k] == cur) {
				q[n - 1].ur = ch->quad.ur;
				q[n - 1].lr = ch->quad.lr;
				continue;
			}
			if (n == cap) {
				cap = cap ? cap * 2 : 64;
				q = realloc(q, cap * sizeof *q);
				mk = realloc(mk, cap * sizeof *mk);
			}
			q[n] = ch->quad;
			mk[n] = hits;
			n++;
			cur = h.ln[k];
		}
		hits++;
		i += m - 1;   /* résultats sans chevauchement */
	}
	if (n == 0) { free(q); free(mk); return; }
	p->fq = q;
	p->fmark = mk;
	p->nfq = n;
	p->nfhits = hits;
}

/* rectangle (pixels de la vue) d'un résultat, NULL si inconnu */
static int find_hit_rect(int page, int hit, float *x0, float *y0, float *x1, float *y1)
{
	Tab *t = T;
	Page *p = &t->pages[page];
	fz_matrix m = view_ctm(t->rot, t->scale);
	double X = p->left - floor(t->sx), Y = p->top - floor(t->sy);
	int k, any = 0;
	for (k = 0; k < p->nfq; k++) {
		fz_rect r;
		if (p->fmark[k] != hit) continue;
		r = fz_transform_rect(fz_rect_from_quad(p->fq[k]), m);
		if (!any || r.x0 < *x0) *x0 = r.x0;
		if (!any || r.y0 < *y0) *y0 = r.y0;
		if (!any || r.x1 > *x1) *x1 = r.x1;
		if (!any || r.y1 > *y1) *y1 = r.y1;
		any = 1;
	}
	if (!any) return 0;
	*x0 += (float)(X - p->pbox.x0); *x1 += (float)(X - p->pbox.x0);
	*y0 += (float)(Y - p->pbox.y0); *y1 += (float)(Y - p->pbox.y0);
	return 1;
}

/* hauteur à l'écran (pixels) du texte d'un résultat */
static double find_hit_height(int page, int hit)
{
	Page *p = &T->pages[page];
	int k;
	for (k = 0; k < p->nfq; k++)
		if (p->fmark[k] == hit) {
			fz_quad v = fz_transform_quad(p->fq[k], view_ctm(T->rot, T->scale));
			return hypot(v.ll.x - v.ul.x, v.ll.y - v.ul.y);
		}
	return 0;
}

/* Amène le résultat courant à l'écran, s'il n'y est pas déjà. Le zoom ne change que si
   le texte est illisible (plan entier à l'écran) : on zoome alors pour qu'il soit lisible. */
static void find_show(void)
{
	Tab *t = T;
	float x0, y0, x1, y1;
	double m = 40 * ui, th;
	if (find_page < 0) return;
	show_row_of(find_page);
	if (!find_hit_rect(find_page, find_hit, &x0, &y0, &x1, &y1)) return;
	th = find_hit_height(find_page, find_hit);
	if (th > 0 && th < 7 * ui) {
		int L = t->level + (int)lround(LPO * log2(22 * ui / th));
		L = grid_floor(L + GRID / 2);
		t->fit_mode = FIT_NONE;
		zoom_at(L, (x0 + x1) / 2.0, (y0 + y1) / 2.0);
		if (!find_hit_rect(find_page, find_hit, &x0, &y0, &x1, &y1)) return;
		x0 -= (float)vw; x1 += (float)vw;   /* force le centrage ci-dessous */
	}
	if (x0 < m || y0 < m || x1 > vw - m || y1 > vh - m) {
		t->sx += (x0 + x1) / 2.0 - vw / 2.0;
		t->sy += (y0 + y1) / 2.0 - vh / 2.0;
		clamp_scroll();
	}
	view_dirty = dirty = 1;
}

/* Résultat suivant (dir = +1) ou précédent (-1). Si la page concernée n'a pas encore été
   cherchée, on attend (find_want) et l'on y va dès que ses résultats arrivent. */
static void find_move(int dir)
{
	Tab *t = T;
	int i, k, start, from_hit;
	if (!find_active()) return;
	find_want = 0;
	from_hit = find_page >= 0;
	if (from_hit) {
		int h = find_hit + dir;
		if (h >= 0 && h < t->pages[find_page].nfhits) {
			find_hit = h;
			find_show();
			return;
		}
		start = find_page;
	} else {
		start = current_page() - dir;   /* la page courante est examinée en premier */
	}
	for (k = 1; k <= t->npages; k++) {
		Page *p;
		i = ((start + dir * k) % t->npages + t->npages) % t->npages;
		p = &t->pages[i];
		if (p->fgen != find_gen) { find_want = dir; return; }   /* pas encore cherchée : on attend */
		if (p->nfhits > 0) {
			if (from_hit && (dir > 0 ? i <= start : i >= start))
				set_toast(dir > 0 ? "Fin du document : reprise au d\xc3\xa9""but"
						: "D\xc3\xa9""but du document : reprise \xc3\xa0 la fin");
			find_page = i;
			find_hit = dir > 0 ? 0 : p->nfhits - 1;
			find_show();
			return;
		}
	}
}

/* totaux pour la barre : résultats trouvés, rang du courant (-1 tant que des pages
   qui le précèdent n'ont pas été cherchées), pages restant à chercher */
static void find_counts(int *total, int *rank, int *pending)
{
	Tab *t = T;
	int i, before = 0;
	*total = *pending = 0;
	*rank = 0;
	for (i = 0; i < t->npages; i++) {
		Page *p = &t->pages[i];
		if (p->fgen != find_gen) { (*pending)++; if (i < find_page) before = 1; continue; }
		if (i < find_page) *rank += p->nfhits;
		*total += p->nfhits;
	}
	if (find_page >= 0) *rank += find_hit + 1;
	if (before) *rank = -1;
}

/* état de la recherche (banc de test) */
void core_find_info(int *total, int *rank, int *pending, int *page)
{
	*total = *rank = *pending = 0;
	*page = -1;
	if (!find_active()) return;
	find_counts(total, rank, pending);
	*page = find_page;
}

/* texte du champ de recherche, curseur et autre bout de la sélection (banc de test) */
const char *core_find_text(int *cur, int *anchor)
{
	*cur = find_cur;
	*anchor = find_anchor;
	return find_q;
}

/* une tranche de recherche (appelée à chaque image) */
static void find_step(void)
{
	Tab *t = T;
	double t0 = platform_time();
	int k, start, done_any = 0;
	find_more = 0;
	if (!find_active() || t0 < find_due) return;
	find_due = 0;
	start = find_page >= 0 ? find_page : current_page();
	for (k = 0; k < t->npages; k++) {
		int i = (start + k) % t->npages;
		Page *p = &t->pages[i];
		int ss, ls;
		if (p->fgen == find_gen) continue;
		mutex_lock(&mu);            /* le texte est publié par les chargeurs sous ce verrou */
		ss = p->sstate;
		ls = p->lstate;
		mutex_unlock(&mu);
		if (ss == L_ERROR || ls == L_ERROR) {   /* page illisible : rien à y trouver */
			free(p->fq); free(p->fmark); p->fq = NULL; p->fmark = NULL;
			p->nfq = p->nfhits = 0;
			p->fgen = find_gen;
			done_any = 1;
			continue;
		}
		if (ss != L_READY || !p->stext) continue;
		find_search_page(p);
		p->fgen = find_gen;
		done_any = 1;
		/* tranche limitée pour rester fluide : plus courte pendant un déplacement ou un zoom */
		if (platform_time() - t0 > (drag != DRAG_NONE || auto_active() ? 0.004 : 0.010)) { find_more = 1; break; }
	}
	if (done_any) {
		dirty = 1;
		if (find_want) find_move(find_want);
	}
}

/* ---------- planification ---------- */

/* Tuiles du niveau L couvrant la partie de la page p visible à l'écran, élargie
   de mx, my pixels d'écran de chaque côté. 0 si rien n'est concerné. */
static int tiles_for(Tab *t, Page *p, int L, double mx, double my, int *tx0, int *ty0, int *tx1, int *ty1)
{
	double X = p->left - floor(t->sx), Y = p->top - floor(t->sy);
	double u0 = fmax(0, -X - mx), u1 = fmin(p->pw, vw - X + mx);
	double v0 = fmax(0, -Y - my), v1 = fmin(p->ph, vh - Y + my);
	double k = L == t->level ? 1 : level_scale(L) / t->scale;
	fz_irect pb = level_pbox(t, p, L);
	int nx = (pb.x1 - pb.x0 - 1) / TILE, ny = (pb.y1 - pb.y0 - 1) / TILE;
	if (u0 >= u1 || v0 >= v1 || pb.x1 <= pb.x0 || pb.y1 <= pb.y0) return 0;
	*tx0 = clampi((int)floor(((u0 + p->pbox.x0) * k - pb.x0) / TILE), 0, nx);
	*tx1 = clampi((int)floor(((u1 + p->pbox.x0) * k - pb.x0 - 1e-3) / TILE), 0, nx);
	*ty0 = clampi((int)floor(((v0 + p->pbox.y0) * k - pb.y0) / TILE), 0, ny);
	*ty1 = clampi((int)floor(((v1 + p->pbox.y0) * k - pb.y0 - 1e-3) / TILE), 0, ny);
	return 1;
}

/* distance (pixels d'écran) entre le centre d'une tuile du niveau L et le centre de la vue */
static double tile_dist(Tab *t, Page *p, int L, fz_irect pb, int tx, int ty)
{
	double k = L == t->level ? 1 : level_scale(L) / t->scale;
	double X = p->left - floor(t->sx), Y = p->top - floor(t->sy);
	double x = X + (pb.x0 + (tx + 0.5) * TILE) / k - p->pbox.x0;
	double y = Y + (pb.y0 + (ty + 0.5) * TILE) / k - p->pbox.y0;
	return hypot(x - vw * 0.5, y - vh * 0.5);
}

static size_t want_bytes;   /* mémoire des tuiles voulues dans la passe en cours */

static void want(Job *j, double key)
{
	if (j->used == gen) {           /* déjà demandé dans cette passe : on garde la priorité la plus forte */
		if (key < j->key) j->key = key;
		if (key < 2e9) j->vis_gen = gen;
		return;
	}
	j->used = gen;
	j->key = key;
	if (key < 2e9) j->vis_gen = gen;
	if (j->state == J_FAILED) return;
	want_bytes += j->bytes ? j->bytes : TILE_BYTES;
	if (j->state == J_IDLE || j->state == J_QUEUED) jv_push(&wq_next, j);
}

typedef struct { Job *j; double d; } Cand;
static Cand *cands;
static int ncand, cand_cap;

static int cmp_cand(const void *a, const void *b)
{
	double x = ((const Cand *)a)->d, y = ((const Cand *)b)->d;
	return x < y ? -1 : x > y;
}

/* Anticipation : tuiles du niveau L autour de la vue (marge mx, my), des plus
   proches aux plus lointaines, tant que le budget le permet. */
static void want_area(Tab *t, int i, int L, double mx, double my, double base, size_t limit)
{
	Page *p = &t->pages[i];
	fz_irect pb;
	int a0, b0, a1, b1, tx, ty, k;
	if (want_bytes >= limit || !tiles_for(t, p, L, mx, my, &a0, &b0, &a1, &b1)) return;
	pb = level_pbox(t, p, L);
	ncand = 0;
	for (ty = b0; ty <= b1; ty++)
		for (tx = a0; tx <= a1; tx++) {
			if (ncand == cand_cap) {
				cand_cap = cand_cap ? cand_cap * 2 : 1024;
				cands = realloc(cands, cand_cap * sizeof *cands);
			}
			cands[ncand].j = NULL;
			cands[ncand].d = tile_dist(t, p, L, pb, tx, ty);
			cands[ncand].j = (Job *)(intptr_t)(ty * (a1 - a0 + 1) + (tx - a0));   /* indice, résolu après le tri */
			ncand++;
		}
	if (ncand > 1) qsort(cands, ncand, sizeof *cands, cmp_cand);
	for (k = 0; k < ncand && want_bytes < limit; k++) {
		int idx = (int)(intptr_t)cands[k].j;
		want(get_tile(t, i, L, a0 + idx % (a1 - a0 + 1), idx / (a1 - a0 + 1)), base + cands[k].d);
	}
}

static int cmp_key(const void *a, const void *b)
{
	double x = (*(Job *const *)a)->key, y = (*(Job *const *)b)->key;
	return x < y ? -1 : x > y;
}

static int evict_R;

static int cmp_used(const void *a, const void *b)
{
	const Job *x = *(Job *const *)a, *y = *(Job *const *)b;
	long long dx, dy;
	if (x->used != y->used) return x->used < y->used ? -1 : 1;
	/* à âge égal, on libère d'abord les niveaux éloignés du zoom courant (l'aperçu est à INT_MIN) */
	dx = llabs((long long)x->level - evict_R);
	dy = llabs((long long)y->level - evict_R);
	return dx > dy ? -1 : dx < dy;
}

static int evict_cur;

static int cmp_lused(const void *a, const void *b)
{
	const Page *x = &T->pages[*(const int *)a], *y = &T->pages[*(const int *)b];
	int dx = abs(*(const int *)a - evict_cur), dy = abs(*(const int *)b - evict_cur);
	if (x->lused != y->lused) return x->lused < y->lused ? -1 : 1;
	return dx > dy ? -1 : dx < dy;
}

static void evict(void)
{
	static Job **cand;
	static int ccap;
	Tab *t = T;
	int h, n = 0, k;

	/* pages analysées : au-delà du budget, on libère les plus anciennes et les plus
	   éloignées de la page courante (jamais celles qui sont à l'écran) */
	if (t->list_bytes > list_budget) {
		int *idx = malloc(t->npages * sizeof *idx), m = 0;
		evict_cur = current_page();
		for (k = 0; k < t->npages; k++) {
			Page *p = &t->pages[k];
			if (p->lstate == L_READY && !(p->lused == gen && p->urgent) &&
					!(find_active() && p->fgen != find_gen && p->sstate != L_READY))   /* texte pas encore cherché */
				idx[m++] = k;
		}
		if (m > 1) qsort(idx, m, sizeof *idx, cmp_lused);
		mutex_lock(&mu);
		for (k = 0; k < m && t->list_bytes > list_budget / 100 * 85; k++)
			drop_list(t, &t->pages[idx[k]]);
		mutex_unlock(&mu);
		free(idx);
	}

	/* textes extraits : au plus 6 pages hors écran ; pendant une recherche, tous ceux
	   qui tiennent dans le budget (pour chercher autre chose sans tout réextraire) */
	mutex_lock(&mu);   /* l'état du texte est modifié par les chargeurs sous ce verrou */
	if (find_active()) {
		size_t sb = 0, sbudget = list_budget / 4;
		for (k = 0; k < t->npages; k++)
			if (t->pages[k].sstate == L_READY) sb += t->pages[k].sbytes;
		if (sb > sbudget) {
			int cur = current_page(), dd;
			for (dd = t->npages; dd > 0 && sb > sbudget / 10 * 9; dd--) {
				int side;
				for (side = 0; side < 2; side++) {
					int i = side ? cur - dd : cur + dd;
					Page *p;
					if (i < 0 || i >= t->npages) continue;
					p = &t->pages[i];
					if (p->sstate == L_READY && p->fgen == find_gen && !(p->lused == gen && p->urgent) &&
							!(sel_on && sel_tab == t && sel_page == i)) {
						sb -= p->sbytes;
						drop_stext(p);
					}
				}
			}
		}
	} else {
		int ns = 0;
		for (k = 0; k < t->npages; k++)
			if (t->pages[k].sstate == L_READY) ns++;
		for (k = 0; k < t->npages && ns > 6; k++) {
			Page *p = &t->pages[k];
			if (p->sstate == L_READY && !(p->lused == gen && p->urgent) && !(sel_on && sel_tab == t && sel_page == k)) {
				drop_stext(p);
				ns--;
			}
		}
	}
	mutex_unlock(&mu);

	/* tuiles */
	if (t->tex_bytes <= tex_budget && t->njobs < 40000) return;
	evict_R = render_level(t, t->level);
	if (ccap < t->njobs) { ccap = t->njobs * 2; cand = realloc(cand, ccap * sizeof *cand); }
	mutex_lock(&mu);
	for (h = 0; h < HASH_SIZE; h++) {
		Job *j;
		for (j = t->htab[h]; j; j = j->hnext)
			if (j->used != gen && (j->state == J_READY || j->state == J_IDLE || j->state == J_FAILED))
				cand[n++] = j;
	}
	if (n > 1) qsort(cand, n, sizeof *cand, cmp_used);
	for (k = 0; k < n; k++) {
		Job *j = cand[k];
		if (j->state != J_READY) job_free(j);
		else if (t->tex_bytes > tex_budget / 10 * 8) job_free(j);
	}
	mutex_unlock(&mu);
}

/* (sous mu) met une page dans la file d'analyse */
static void queue_page(Tab *t, int i, int urgent)
{
	Page *p = &t->pages[i];
	p->lused = gen;
	p->urgent = urgent;
	if (p->lstate == L_NONE) p->lstate = L_QUEUED;
	if (p->lstate == L_QUEUED) t->lq[t->nlq++] = i;
}

static void schedule(void)
{
	static int *order;
	static int ocap;
	Tab *t = T;
	int first, last, i, k, cur, *tmp, n = 0, nvis, d, R, up, dn, all_ready = 1;
	double cx = vw * 0.5, cy = vh * 0.5;
	size_t limit = tex_budget / 10 * 7;
	if (!has_doc() || vw <= 0 || vh <= 0) return;
	gen++;
	t->last_gen = gen;
	wq_next.n = 0;
	want_bytes = 0;
	visible_range(&first, &last);
	cur = clampi(current_page(), first, last);
	R = render_level(t, t->level);
	up = grid_floor(t->level) + GRID;      /* niveau d'un cran de molette en avant / en arrière */
	dn = grid_ceil(t->level) - GRID;
	if (up > t->max_level) up = INT_MIN;
	if (dn < t->min_level) dn = INT_MIN;

	mutex_lock(&mu);
	tmp = t->lq_old; t->lq_old = t->lq; t->lq = tmp;
	t->nlq_old = t->nlq;
	t->nlq = t->lq_pos = 0;

	/* pages visibles, de la plus centrale vers l'extérieur, puis les voisines */
	if (ocap < t->npages + 8) { ocap = t->npages + 8; order = realloc(order, ocap * sizeof *order); }
	order[n++] = cur;
	for (d = 1; cur - d >= first || cur + d <= last; d++) {
		if (cur + d <= last) order[n++] = cur + d;
		if (cur - d >= first) order[n++] = cur - d;
	}
	nvis = n;
	/* voisines : les pages de la rangée suivante et de la précédente */
	if (last + 1 < t->npages) {
		Row *nr = &t->rows[t->pages[last + 1].row];
		for (k = 0; k < nr->n; k++) order[n++] = nr->first + k;
	}
	if (first - 1 >= 0) {
		Row *pr = &t->rows[t->pages[first - 1].row];
		for (k = pr->n - 1; k >= 0; k--) order[n++] = pr->first + k;
	}

	/* passe 1 : analyse des pages, tuiles visibles et couronne, pages voisines */
	for (k = 0; k < n; k++) {
		Page *p;
		Job *pj;
		int visible, a0, b0, a1, b1, r0, s0, r1, s1, tx, ty, has_fb;
		double X, Y, pdist;
		fz_irect pb;
		i = order[k];
		p = &t->pages[i];
		queue_page(t, i, 1);
		if (p->lstate != L_READY) {
			if (k < nvis && p->lstate != L_ERROR) all_ready = 0;
			continue;
		}
		visible = k < nvis;
		if (visible && p->sstate == L_NONE) p->sstate = L_QUEUED;   /* texte pour la sélection */
		X = p->left - floor(t->sx);
		Y = p->top - floor(t->sy);
		pdist = hypot(X + p->pw / 2.0 - cx, Y + p->ph / 2.0 - cy);
		pb = level_pbox(t, p, R);
		if (!visible) {
			/* page voisine qui tiendra entièrement à l'écran : calculée en entier -> Page suivante instantané */
			if (p->pw <= vw && p->ph <= vh) {
				int nx = (pb.x1 - pb.x0 - 1) / TILE, ny = (pb.y1 - pb.y0 - 1) / TILE;
				for (ty = 0; ty <= ny; ty++)
					for (tx = 0; tx <= nx; tx++)
						want(get_tile(t, i, R, tx, ty), 2.5e9 + pdist + (ty * (nx + 1) + tx));
			}
			continue;
		}
		/* Aperçu basse résolution : seulement si on est zoomé bien au-delà de sa
		   résolution et qu'on n'a rien d'autre à étirer en attendant les tuiles. */
		pj = hfind(t, i, PREVIEW_LEVEL, 0, 0);
		has_fb = (pj && (pj->state == J_READY || pj->state == J_DONE)) || p->ready != NULL;
		if (!pj && !has_fb) pj = get_preview(t, i);
		if (pj && !has_fb && level_scale(R) > pj->scale * 1.5) want(pj, pdist);
		if (!tiles_for(t, p, R, 0, 0, &a0, &b0, &a1, &b1)) continue;
		tiles_for(t, p, R, TILE, TILE, &r0, &s0, &r1, &s1);
		for (ty = s0; ty <= s1; ty++)
			for (tx = r0; tx <= r1; tx++) {
				int inview = tx >= a0 && tx <= a1 && ty >= b0 && ty <= b1;
				want(get_tile(t, i, R, tx, ty), (inview ? 1e9 : 2e9) + tile_dist(t, p, R, pb, tx, ty));
			}
	}

	/* passe 2 : crans de zoom voisins sur la zone visible (en arrière, la zone s'élargit) */
	for (k = 0; k < nvis; k++) {
		i = order[k];
		if (t->pages[i].lstate != L_READY) continue;
		if (dn != INT_MIN && dn != R) want_area(t, i, dn, vw * 0.15, vh * 0.15, 3e9, limit);
		if (up != INT_MIN && up != R) want_area(t, i, up, 0, 0, 3.5e9, limit);
	}

	/* passe 3 : le reste de la page au niveau courant (déplacements), dans le budget */
	for (k = 0; k < nvis && want_bytes < limit; k++) {
		int a = vw / TILE + 2, b = vh / TILE + 2, m = 0;
		size_t room = (limit - want_bytes) / TILE_BYTES;
		i = order[k];
		if (t->pages[i].lstate != L_READY) continue;
		while (m < 64 && (size_t)((a + 2 * (m + 1)) * (b + 2 * (m + 1)) - a * b) <= room) m++;
		if (m > 0) want_area(t, i, R, (double)m * TILE, (double)m * TILE, 5e9, limit);
	}

	/* recherche en cours : il faut le texte de toutes les pages, en partant de la page
	   courante. Les pages pas encore analysées le sont quelques-unes à la fois (au-delà
	   du budget mémoire, leur display list sera libérée une fois le texte extrait). */
	stext_from = find_active() ? cur : 0;
	if (find_active()) {
		int pending = 0;
		for (d = 0; d < t->npages; d++) {
			Page *p;
			i = (cur + d) % t->npages;
			p = &t->pages[i];
			if (p->fgen == find_gen || p->sstate == L_READY || p->sstate == L_ERROR || p->lstate == L_ERROR) continue;
			if (p->lstate == L_READY) {
				if (p->sstate == L_NONE) p->sstate = L_QUEUED;
				p->lused = gen;
				pending++;
			} else if (p->lused == gen) {
				pending++;
			} else if (pending < 2 * nloaders + 2) {
				queue_page(t, i, 0);
				pending++;
			}
		}
	}

	/* passe 4 : analyse de toutes les autres pages en tâche de fond, des plus proches
	   aux plus lointaines, tant que la mémoire des pages analysées le permet */
	if (all_ready) {
		size_t est, sum = t->list_bytes;
		int nready = 0;
		for (k = 0; k < t->npages; k++)
			if (t->pages[k].lstate == L_READY) nready++;
		est = nready ? t->list_bytes / nready : (size_t)16 << 20;
		for (d = 1; d < t->npages; d++) {
			int side;
			for (side = 0; side < 2; side++) {
				Page *p;
				i = side ? cur - d : cur + d;
				if (i < 0 || i >= t->npages) continue;
				p = &t->pages[i];
				if (p->lused == gen) continue;
				if (p->lstate == L_READY) { p->lused = gen; p->urgent = 0; continue; }
				if (p->lstate == L_ERROR || sum + est > list_budget / 10 * 7) continue;
				queue_page(t, i, 0);
				sum += est;
			}
		}
	}

	/* pages qui ne sont plus voulues */
	for (k = 0; k < t->nlq_old; k++) {
		Page *p = &t->pages[t->lq_old[k]];
		if (p->lstate == L_QUEUED && p->lused != gen) p->lstate = L_NONE;
	}
	{
		int need = 0, idle = 0;
		for (k = 0; k < t->nlq; k++)
			if (t->pages[t->lq[k]].urgent && t->pages[t->lq[k]].lstate == L_QUEUED) need++;
		for (k = 0; k < nloaders; k++) {
			if (!loader_busy[k]) idle++;
			else if (loader_tab[k] == t && loader_page[k] >= 0 && t->pages[loader_page[k]].lused != gen)
				t->pages[loader_page[k]].lcookie.abort = 1;
		}
		/* une page à l'écran attend alors que tous les chargeurs analysent des pages
		   lointaines : on en interrompt (elles seront reprises plus tard) */
		for (k = 0; k < nloaders && need > idle; k++)
			if (loader_busy[k] && loader_tab[k] == t && loader_page[k] >= 0 && !t->pages[loader_page[k]].urgent) {
				t->pages[loader_page[k]].lcookie.abort = 1;
				need--;
			}
	}

	/* nouvelle file de travail */
	for (k = wq_pos; k < wq.n; k++)
		if (wq.v[k]->state == J_QUEUED && wq.v[k]->used != gen) wq.v[k]->state = J_IDLE;
	if (wq_next.n > 1) qsort(wq_next.v, wq_next.n, sizeof *wq_next.v, cmp_key);
	for (k = 0; k < wq_next.n; k++) wq_next.v[k]->state = J_QUEUED;
	{ JobVec tv = wq; wq = wq_next; wq_next = tv; }
	wq_pos = 0;
	for (k = 0; k < nworkers; k++)
		if (running[k] && running[k]->used != gen) running[k]->cookie.abort = 1;
	cond_broadcast(&cv_work);
	cond_broadcast(&cv_load);
	mutex_unlock(&mu);

	evict();
}

/* ---------- résultats des threads ---------- */

int core_poll(void)
{
	Job *list;
	int changed = 0, relayout = 0, k, ti;
	mutex_lock(&mu);
	if (resched) {
		resched = 0; need_schedule = 1; changed = 1;
		/* PDF abîmé : la taille réelle d'une page diffère de celle annoncée -> on corrige */
		for (ti = 0; ti < ntabs; ti++) {
			Tab *t = tabs[ti];
			for (k = 0; k < t->npages; k++)
				if (t->pages[k].bounds_differ) {
					t->pages[k].bounds = t->pages[k].lbounds;
					t->pages[k].bounds_differ = 0;
					t->needs_relayout = 1;
					if (t == T) relayout = 1;
				}
		}
	}
	list = done_head;
	done_head = NULL;
	{
		/* miniatures : la page 1 d'un fichier ouvert est prête -> on en confie une copie
		   aux chargeurs ; celles qui sont faites sont enregistrées pour la page d'accueil */
		ThumbJob *done = thumb_done_q, *j;
		thumb_done_q = NULL;
		for (ti = 0; ti < ntabs; ti++) thumb_enqueue(tabs[ti]);
		mutex_unlock(&mu);
		while (done) {
			j = done;
			done = j->next;
			if (j->png) history_thumb_ready(j->path, j->png, j->w, j->h);
			fz_drop_buffer(ctx, j->png);
			free(j->path);
			free(j);
			changed = 1;
		}
	}
	if (relayout) sync_view();
	/* Enregistrement des tuiles calculées. Rien n'est envoyé à la carte graphique ici :
	   c'est fait à l'affichage, pour les seules tuiles à l'écran (promote). */
	while (list) {
		Job *j = list;
		list = j->dnext;
		j->dnext = NULL;
		if (j->dropped) {
			free(j->pk);
			free(j);
			continue;
		}
		j->bytes = (size_t)(j->rect.x1 - j->rect.x0) * (j->rect.y1 - j->rect.y0) * 4;
		mutex_lock(&mu);
		j->state = J_READY;
		mutex_unlock(&mu);
		j->tab->tex_bytes += j->bytes;
		tex_total += j->bytes;
		pk_total += j->pk_bytes;
		ready_add(&j->tab->pages[j->page], j);
		changed = 1;
	}
	if (changed) dirty = 1;
	return changed;
}

int core_busy(void)
{
	int busy, k;
	mutex_lock(&mu);
	busy = nrunning > 0 || any_loader_busy() || done_head != NULL || resched;
	for (k = wq_pos; !busy && k < wq.n; k++)
		if (wq.v[k]->state == J_QUEUED) busy = 1;
	if (T && T->lq)
		for (k = T->lq_pos; !busy && k < T->nlq; k++)
			if (T->pages[T->lq[k]].lstate == L_QUEUED) busy = 1;
	mutex_unlock(&mu);
	return busy || view_dirty || need_schedule;
}

/* 1 si toutes les tuiles visibles sont nettes (pour les mesures et l'indicateur) */
int core_view_complete(void)
{
	int first, last, i, a0, b0, a1, b1, tx, ty, R;
	if (!has_doc()) return 1;
	if (view_dirty || need_schedule) return 0;
	visible_range(&first, &last);
	R = render_level(T, T->level);
	for (i = first; i <= last; i++) {
		Page *p = &T->pages[i];
		if (p->lstate == L_ERROR) continue;
		if (p->lstate != L_READY) return 0;
		if (!tiles_for(T, p, R, 0, 0, &a0, &b0, &a1, &b1)) continue;
		for (ty = b0; ty <= b1; ty++)
			for (tx = a0; tx <= a1; tx++) {
				Job *j = hfind(T, i, R, tx, ty);
				if (!j || (j->state != J_READY && j->state != J_FAILED)) return 0;
				if (j->state == J_READY && !drawable(j) && !j->notex) return 0;   /* texture pas encore envoyée */
			}
	}
	return 1;
}

/* ---------- texte et icônes de l'interface (rendus par MuPDF) ---------- */

typedef struct { char s[512]; int px, bold; void *tex; int w, h; unsigned used; } TextTex;
#define NTEXT 400
static TextTex texts[NTEXT];
static unsigned text_clock;
static fz_font *font_regular, *font_bold;

static TextTex *text_get(const char *s, int px, int bold)
{
	int i, slot = 0;
	TextTex *t;
	fz_text *text = NULL;
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	for (i = 0; i < NTEXT; i++)
		if (texts[i].px == px && texts[i].bold == bold && !strcmp(texts[i].s, s)) {
			texts[i].used = ++text_clock;
			return &texts[i];
		}
	for (i = 1; i < NTEXT; i++)
		if (texts[i].used < texts[slot].used) slot = i;
	t = &texts[slot];
	if (t->tex) gfx_tex_free(t->tex);
	memset(t, 0, sizeof *t);
	snprintf(t->s, sizeof t->s, "%s", s);
	t->px = px;
	t->bold = bold;
	t->used = ++text_clock;
	fz_var(text);
	fz_var(pix);
	fz_var(dev);
	fz_try(ctx) {
		fz_font *font = bold ? font_bold : font_regular;
		float asc = fz_font_ascender(ctx, font), desc = fz_font_descender(ctx, font);
		float base = ceilf(asc * px) + 1;
		float white[3] = { 1, 1, 1 };
		fz_matrix end;
		text = fz_new_text(ctx);
		end = fz_show_string(ctx, text, font, fz_make_matrix((float)px, 0, 0, (float)-px, 1, base), s, 0, 0, FZ_BIDI_LTR, FZ_LANG_UNSET);
		t->w = (int)ceilf(end.e) + 2;
		t->h = (int)ceilf((asc - desc) * px) + 2;
		pix = fz_new_pixmap(ctx, fz_device_bgr(ctx), t->w, t->h, NULL, 1);
		fz_clear_pixmap(ctx, pix);
		dev = fz_new_draw_device(ctx, fz_identity, pix);
		fz_fill_text(ctx, dev, text, fz_identity, fz_device_bgr(ctx), white, 1, fz_default_color_params);
		fz_close_device(ctx, dev);
		t->tex = gfx_tex_create(t->w, t->h, fz_pixmap_samples(ctx, pix), (int)fz_pixmap_stride(ctx, pix));
	}
	fz_always(ctx) {
		fz_drop_device(ctx, dev);
		fz_drop_text(ctx, text);
		fz_drop_pixmap(ctx, pix);
	}
	fz_catch(ctx) {
		t->w = t->h = 0;
	}
	return t;
}

static int text_width(const char *s, int px, int bold) { return text_get(s, px, bold)->w; }

/* largeur d'un texte sans créer de texture */
static float text_measure(const char *s, int px, int bold)
{
	fz_text *text = NULL;
	float w = 0;
	fz_var(text);
	fz_try(ctx) {
		fz_matrix end;
		text = fz_new_text(ctx);
		end = fz_show_string(ctx, text, bold ? font_bold : font_regular, fz_make_matrix((float)px, 0, 0, (float)-px, 1, 0),
				s, 0, 0, FZ_BIDI_LTR, FZ_LANG_UNSET);
		w = end.e + 2;
	}
	fz_always(ctx)
		fz_drop_text(ctx, text);
	fz_catch(ctx)
		w = 0;
	return w;
}

static int draw_text(const char *s, int px, int bold, float x, float y, unsigned argb)
{
	TextTex *t = text_get(s, px, bold);
	if (t->tex)
		gfx_image(t->tex, 0, 0, (float)t->w, (float)t->h, x, y, x + t->w, y + t->h, argb);
	return t->w;
}

/* abscisse de chaque limite de caractère de find_q depuis le début du texte (x[i] pour
   l'octet i quand un caractère y commence, et x[strlen]) : même calcul que fz_show_string */
static float glyph_advance(int ucs, int px)
{
	float adv = 0;
	fz_var(adv);
	fz_try(ctx) {
		fz_font *f = NULL;
		int gid = fz_encode_character_with_fallback(ctx, font_regular, ucs, 0, FZ_LANG_UNSET, &f);
		if (gid >= 0) adv = fz_advance_glyph(ctx, f, gid, 0) * px;
	}
	fz_catch(ctx)
		adv = 0;
	return adv;
}

static void find_layout(int px, float *x)
{
	int i = 0, ucs;
	float acc = 0;
	x[0] = 0;
	while (find_q[i]) {
		int k = fz_chartorune(&ucs, find_q + i), j;
		acc += glyph_advance(ucs, px);
		for (j = 1; j <= k; j++) x[i + j] = acc;   /* octets de suite : même abscisse que la limite suivante */
		i += k;
	}
}

/* position du curseur pour un clic à l'abscisse x (vue) : la limite la plus proche,
   ou (nearest = 0) le début du caractère sous le clic */
static int find_pos_at(int x, int nearest)
{
	float gx[sizeof find_q];
	int i = 0, best = 0;
	float d = 1e30f;
	find_layout(find_px, gx);
	for (;;) {
		float e = fabsf(find_tx + gx[i] - x);
		int nx = utf8_next(find_q, i);
		if (!nearest) {
			if (!find_q[i] || x < find_tx + gx[nx]) return i;
		} else if (e < d) { d = e; best = i; }
		if (!find_q[i]) break;
		i = nx;
	}
	return best;
}

/* icônes de rotation (flèche circulaire), dessinées avec MuPDF */
static void *icon_rot[2];
static int icon_size, icon_w;

static void *make_rot_icon(int size, int clockwise)
{
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	fz_path *arc = NULL, *head = NULL;
	fz_stroke_state *ss = NULL;
	void *tex = NULL;
	fz_var(pix); fz_var(dev); fz_var(arc); fz_var(head); fz_var(ss);
	fz_try(ctx) {
		float c = size / 2.0f, r = size * 0.30f, white[3] = { 1, 1, 1 };
		float a1 = 228 * 3.14159265f / 180, px, py, dx, dy, nx, ny, hl = size * 0.32f, hw = size * 0.23f;
		int k, n = 32;
		pix = fz_new_pixmap(ctx, fz_device_bgr(ctx), size, size, NULL, 1);
		fz_clear_pixmap(ctx, pix);
		arc = fz_new_path(ctx);
		for (k = 0; k <= n; k++) {
			/* arc de -48° à 228° parcouru dans le sens horaire (y vers le bas) */
			float a = (-48 + 276.0f * k / n) * 3.14159265f / 180;
			float x = c + r * cosf(a), y = c + r * sinf(a);
			if (!clockwise) x = size - x;
			if (k == 0) fz_moveto(ctx, arc, x, y); else fz_lineto(ctx, arc, x, y);
		}
		/* pointe de flèche au bout de l'arc, dans le sens du parcours */
		px = c + r * cosf(a1); py = c + r * sinf(a1);
		dx = -sinf(a1); dy = cosf(a1);
		if (!clockwise) { px = size - px; dx = -dx; }
		nx = -dy; ny = dx;
		head = fz_new_path(ctx);
		fz_moveto(ctx, head, px + dx * hl * 0.75f, py + dy * hl * 0.75f);
		fz_lineto(ctx, head, px + nx * hw - dx * hl * 0.25f, py + ny * hw - dy * hl * 0.25f);
		fz_lineto(ctx, head, px - nx * hw - dx * hl * 0.25f, py - ny * hw - dy * hl * 0.25f);
		fz_closepath(ctx, head);
		ss = fz_new_stroke_state(ctx);
		ss->linewidth = size * 0.10f;
		dev = fz_new_draw_device(ctx, fz_identity, pix);
		fz_stroke_path(ctx, dev, arc, ss, fz_identity, fz_device_bgr(ctx), white, 1, fz_default_color_params);
		fz_fill_path(ctx, dev, head, 0, fz_identity, fz_device_bgr(ctx), white, 1, fz_default_color_params);
		fz_close_device(ctx, dev);
		tex = gfx_tex_create(size, size, fz_pixmap_samples(ctx, pix), (int)fz_pixmap_stride(ctx, pix));
	}
	fz_always(ctx) {
		fz_drop_device(ctx, dev);
		fz_drop_path(ctx, arc);
		fz_drop_path(ctx, head);
		fz_drop_stroke_state(ctx, ss);
		fz_drop_pixmap(ctx, pix);
	}
	fz_catch(ctx)
		tex = NULL;
	return tex;
}

/* repère du défilement automatique (clic molette maintenu) : rond et 4 flèches */
static void *icon_auto;
static int icon_auto_size;

static void *make_auto_icon(int size)
{
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	fz_path *disc = NULL, *arrows = NULL, *dot = NULL;
	fz_stroke_state *ss = NULL;
	void *tex = NULL;
	fz_var(pix); fz_var(dev); fz_var(disc); fz_var(arrows); fz_var(dot); fz_var(ss);
	fz_try(ctx) {
		float c = size / 2.0f, r = size * 0.44f, dark[3] = { 0.13f, 0.14f, 0.16f }, light[3] = { 0.92f, 0.93f, 0.95f };
		float a = size * 0.30f, w = size * 0.11f, h = size * 0.12f;
		int k, n = 40;
		pix = fz_new_pixmap(ctx, fz_device_bgr(ctx), size, size, NULL, 1);
		fz_clear_pixmap(ctx, pix);
		disc = fz_new_path(ctx);
		dot = fz_new_path(ctx);
		for (k = 0; k < n; k++) {
			float t = k * 6.2831853f / n;
			if (k == 0) {
				fz_moveto(ctx, disc, c + r * cosf(t), c + r * sinf(t));
				fz_moveto(ctx, dot, c + size * 0.07f * cosf(t), c + size * 0.07f * sinf(t));
			} else {
				fz_lineto(ctx, disc, c + r * cosf(t), c + r * sinf(t));
				fz_lineto(ctx, dot, c + size * 0.07f * cosf(t), c + size * 0.07f * sinf(t));
			}
		}
		fz_closepath(ctx, disc);
		fz_closepath(ctx, dot);
		arrows = fz_new_path(ctx);
		for (k = 0; k < 4; k++) {   /* pointes vers le haut, la droite, le bas, la gauche */
			float dx = k == 1 ? 1.0f : k == 3 ? -1.0f : 0.0f, dy = k == 0 ? -1.0f : k == 2 ? 1.0f : 0.0f;
			float tx = c + dx * a, ty = c + dy * a, bx = c + dx * (a - h), by = c + dy * (a - h);
			fz_moveto(ctx, arrows, tx, ty);
			fz_lineto(ctx, arrows, bx - dy * w, by + dx * w);
			fz_lineto(ctx, arrows, bx + dy * w, by - dx * w);
			fz_closepath(ctx, arrows);
		}
		ss = fz_new_stroke_state(ctx);
		ss->linewidth = fmaxf(1.0f, size * 0.05f);
		dev = fz_new_draw_device(ctx, fz_identity, pix);
		fz_fill_path(ctx, dev, disc, 0, fz_identity, fz_device_bgr(ctx), dark, 0.85f, fz_default_color_params);
		fz_stroke_path(ctx, dev, disc, ss, fz_identity, fz_device_bgr(ctx), light, 0.9f, fz_default_color_params);
		fz_fill_path(ctx, dev, arrows, 0, fz_identity, fz_device_bgr(ctx), light, 1, fz_default_color_params);
		fz_fill_path(ctx, dev, dot, 0, fz_identity, fz_device_bgr(ctx), light, 1, fz_default_color_params);
		fz_close_device(ctx, dev);
		tex = gfx_tex_create(size, size, fz_pixmap_samples(ctx, pix), (int)fz_pixmap_stride(ctx, pix));
	}
	fz_always(ctx) {
		fz_drop_device(ctx, dev);
		fz_drop_path(ctx, disc);
		fz_drop_path(ctx, dot);
		fz_drop_path(ctx, arrows);
		fz_drop_stroke_state(ctx, ss);
		fz_drop_pixmap(ctx, pix);
	}
	fz_catch(ctx)
		tex = NULL;
	return tex;
}

/* icône « ouvrir avec un autre logiciel » : fenêtre ouverte en haut à droite, flèche qui en sort */
static void *icon_open;

static void *make_open_icon(int size)
{
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	fz_path *path = NULL;
	fz_stroke_state *ss = NULL;
	void *tex = NULL;
	fz_var(pix); fz_var(dev); fz_var(path); fz_var(ss);
	fz_try(ctx) {
		float s = (float)size, white[3] = { 1, 1, 1 };
		pix = fz_new_pixmap(ctx, fz_device_bgr(ctx), size, size, NULL, 1);
		fz_clear_pixmap(ctx, pix);
		path = fz_new_path(ctx);
		/* cadre ouvert sur le coin haut droit */
		fz_moveto(ctx, path, s * 0.46f, s * 0.20f);
		fz_lineto(ctx, path, s * 0.20f, s * 0.20f);
		fz_lineto(ctx, path, s * 0.20f, s * 0.80f);
		fz_lineto(ctx, path, s * 0.80f, s * 0.80f);
		fz_lineto(ctx, path, s * 0.80f, s * 0.54f);
		/* flèche vers le haut à droite */
		fz_moveto(ctx, path, s * 0.47f, s * 0.53f);
		fz_lineto(ctx, path, s * 0.84f, s * 0.16f);
		fz_moveto(ctx, path, s * 0.58f, s * 0.16f);
		fz_lineto(ctx, path, s * 0.84f, s * 0.16f);
		fz_lineto(ctx, path, s * 0.84f, s * 0.42f);
		ss = fz_new_stroke_state(ctx);
		ss->linewidth = s * 0.09f;
		ss->start_cap = ss->end_cap = FZ_LINECAP_ROUND;
		ss->linejoin = FZ_LINEJOIN_ROUND;
		dev = fz_new_draw_device(ctx, fz_identity, pix);
		fz_stroke_path(ctx, dev, path, ss, fz_identity, fz_device_bgr(ctx), white, 1, fz_default_color_params);
		fz_close_device(ctx, dev);
		tex = gfx_tex_create(size, size, fz_pixmap_samples(ctx, pix), (int)fz_pixmap_stride(ctx, pix));
	}
	fz_always(ctx) {
		fz_drop_device(ctx, dev);
		fz_drop_path(ctx, path);
		fz_drop_stroke_state(ctx, ss);
		fz_drop_pixmap(ctx, pix);
	}
	fz_catch(ctx)
		tex = NULL;
	return tex;
}

/* icône « affichage » : deux pages côte à côte */
static void *icon_view;

static void *make_view_icon(int size)
{
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	fz_path *path = NULL;
	fz_stroke_state *ss = NULL;
	void *tex = NULL;
	fz_var(pix); fz_var(dev); fz_var(path); fz_var(ss);
	fz_try(ctx) {
		float s = (float)size, white[3] = { 1, 1, 1 };
		pix = fz_new_pixmap(ctx, fz_device_bgr(ctx), size, size, NULL, 1);
		fz_clear_pixmap(ctx, pix);
		path = fz_new_path(ctx);
		fz_rectto(ctx, path, s * 0.12f, s * 0.20f, s * 0.45f, s * 0.80f);
		fz_rectto(ctx, path, s * 0.55f, s * 0.20f, s * 0.88f, s * 0.80f);
		ss = fz_new_stroke_state(ctx);
		ss->linewidth = s * 0.09f;
		ss->linejoin = FZ_LINEJOIN_ROUND;
		dev = fz_new_draw_device(ctx, fz_identity, pix);
		fz_stroke_path(ctx, dev, path, ss, fz_identity, fz_device_bgr(ctx), white, 1, fz_default_color_params);
		fz_close_device(ctx, dev);
		tex = gfx_tex_create(size, size, fz_pixmap_samples(ctx, pix), (int)fz_pixmap_stride(ctx, pix));
	}
	fz_always(ctx) {
		fz_drop_device(ctx, dev);
		fz_drop_path(ctx, path);
		fz_drop_stroke_state(ctx, ss);
		fz_drop_pixmap(ctx, pix);
	}
	fz_catch(ctx)
		tex = NULL;
	return tex;
}

static void ensure_icons(void)
{
	int s = (int)lround(20 * ui);
	if (s == icon_size && icon_rot[0]) return;
	if (icon_rot[0]) gfx_tex_free(icon_rot[0]);
	if (icon_rot[1]) gfx_tex_free(icon_rot[1]);
	if (icon_open) gfx_tex_free(icon_open);
	if (icon_view) gfx_tex_free(icon_view);
	icon_view = make_view_icon((int)lround(18 * ui));
	icon_rot[0] = make_rot_icon(s, 0);
	icon_rot[1] = make_rot_icon(s, 1);
	icon_open = make_open_icon((int)lround(18 * ui));
	icon_size = icon_w = s;
}

/* ---------- barre d'onglets ---------- */

typedef struct { float x0, tab_w, avail_x1, plus_x0, plus_x1, ow_x0, pr_x0, vm_x0, ccw_x0, cw_x0, btn_w, top; } BarLayout;

static void line_quad(float x0, float y0, float x1, float y1, float w, unsigned argb);

static void bar_layout(BarLayout *L)
{
	float pad = 6 * ui, plus_w = bar_h * 0.95f, avail, total;
	L->top = floorf(6 * ui);
	L->btn_w = (float)bar_h;
	L->cw_x0 = win_w - pad - L->btn_w;
	L->ccw_x0 = L->cw_x0 - L->btn_w;
	L->vm_x0 = L->ccw_x0 - L->btn_w;
	L->pr_x0 = L->vm_x0 - L->btn_w;
	L->ow_x0 = L->pr_x0 - L->btn_w - 6 * ui;
	L->x0 = pad;
	L->avail_x1 = L->ow_x0 - pad - plus_w;
	avail = fmaxf(L->avail_x1 - L->x0, 1);
	L->tab_w = ntabs ? floorf(fminf(fmaxf(avail / ntabs, 90 * ui), 240 * ui)) : 0;
	total = ntabs * L->tab_w;
	if (ensure_tab_visible && active >= 0) {
		float a0 = active * L->tab_w;
		if (a0 < tab_scroll) tab_scroll = a0;
		if (a0 + L->tab_w > tab_scroll + avail) tab_scroll = a0 + L->tab_w - avail;
		ensure_tab_visible = 0;
	}
	tab_scroll = fmaxf(0, fminf(tab_scroll, fmaxf(0, total - avail)));
	L->plus_x0 = L->x0 + fminf(total, avail) + 2 * ui;
	L->plus_x1 = L->plus_x0 + plus_w;
}

static float tab_x(const BarLayout *L, int i) { return L->x0 + i * L->tab_w - tab_scroll; }

static void close_box(const BarLayout *L, int i, float *x0, float *y0, float *x1, float *y1)
{
	float s = floorf(18 * ui), tx1 = tab_x(L, i) + L->tab_w - 1;
	*x1 = tx1 - floorf(7 * ui);
	*x0 = *x1 - s;
	*y0 = floorf(L->top + (bar_h - L->top - s) / 2);
	*y1 = *y0 + s;
}

static int bar_hit(int x, int y)
{
	BarLayout L;
	int i;
	if (y < 0 || y >= bar_h || x < 0 || x >= win_w) return HIT_NONE;
	bar_layout(&L);
	if (x >= L.cw_x0 && x < L.cw_x0 + L.btn_w) return HIT_ROT_CW;
	if (x >= L.ccw_x0 && x < L.ccw_x0 + L.btn_w) return HIT_ROT_CCW;
	if (x >= L.vm_x0 && x < L.vm_x0 + L.btn_w) return HIT_VIEW;
	if (x >= L.pr_x0 && x < L.pr_x0 + L.btn_w) return HIT_PROPS;
	if (x >= L.ow_x0 && x < L.ow_x0 + L.btn_w) return HIT_OPENWITH;
	if (x >= L.plus_x0 && x < L.plus_x1) return HIT_PLUS;
	if (x >= L.avail_x1 || y < L.top) return HIT_NONE;
	for (i = 0; i < ntabs; i++) {
		float x0 = tab_x(&L, i), x1 = x0 + L.tab_w, c0, c1, d0, d1;
		if (x < x0 || x >= x1) continue;
		close_box(&L, i, &c0, &d0, &c1, &d1);
		if (x >= c0 && x < c1 && y >= d0 - 4 * ui && y < d1 + 4 * ui) return HIT_CLOSE + i;
		return HIT_TAB + i;
	}
	return HIT_NONE;
}

/* nom raccourci avec « … » pour tenir dans la largeur de l'onglet */
static const char *tab_label(Tab *t, int px, int maxw)
{
	int lo, hi, n;
	const char *s = t->name ? t->name : "";
	char buf[sizeof t->label];
	if (t->label_w == maxw && t->label_px == px) return t->label;
	t->label_w = maxw;
	t->label_px = px;
	if (text_measure(s, px, 0) <= maxw) {
		snprintf(t->label, sizeof t->label, "%s", s);
		return t->label;
	}
	n = (int)strlen(s);
	lo = 0; hi = n;
	while (lo < hi) {   /* plus long préfixe (en caractères UTF-8 entiers) qui tient avec « … » */
		int mid = (lo + hi + 1) / 2, m = mid;
		while (m > 0 && (s[m] & 0xc0) == 0x80) m--;
		snprintf(buf, sizeof buf, "%.*s\xe2\x80\xa6", m, s);
		if (text_measure(buf, px, 0) <= maxw) lo = mid; else hi = mid - 1;
	}
	while (lo > 0 && (s[lo] & 0xc0) == 0x80) lo--;
	snprintf(t->label, sizeof t->label, "%.*s\xe2\x80\xa6", lo, s);
	return t->label;
}

static void draw_tabbar(void)
{
	BarLayout L;
	int i, px = (int)lround(13 * ui);
	float c0, d0, c1, d1;
	bar_layout(&L);
	gfx_rect(0, 0, (float)win_w, (float)bar_h, 0xff222427);
	gfx_rect(0, bar_h - 1.0f, (float)win_w, (float)bar_h, 0xff18191b);
	for (i = 0; i < ntabs; i++) {
		Tab *t = tabs[i];
		float x0 = tab_x(&L, i), x1 = x0 + L.tab_w - 1, ty;
		int act = i == active, hv = hover == HIT_TAB + i || hover == HIT_CLOSE + i;
		const char *lab;
		TextTex *tt;
		if (x1 < 0 || x0 > L.avail_x1) continue;
		gfx_rect(x0, L.top, x1, act ? (float)bar_h : bar_h - 1.0f,
				act ? 0xff000000 | BG_COLOR : hv ? 0xff313337 : 0xff2a2c2f);
		if (act) gfx_rect(x0, L.top, x1, L.top + 2 * ui, 0xff4a90d9);
		lab = tab_label(t, px, (int)(x1 - x0 - 10 * ui - 30 * ui));
		tt = text_get(lab, px, 0);
		ty = floorf(L.top + (bar_h - L.top - tt->h) / 2.0f) + 1;
		draw_text(lab, px, 0, x0 + floorf(10 * ui), ty, act ? 0xffffffff : hv ? 0xffd8dce2 : 0xff9ea4ac);
		close_box(&L, i, &c0, &d0, &c1, &d1);
		if (hover == HIT_CLOSE + i) gfx_rect(c0, d0, c1, d1, 0xff4b4f55);
		if (act || hv) {
			TextTex *xt = text_get("\xc3\x97", (int)lround(16 * ui), 0);
			draw_text("\xc3\x97", (int)lround(16 * ui), 0, floorf((c0 + c1 - xt->w) / 2) + 1,
					floorf((d0 + d1 - xt->h) / 2), act ? 0xffd0d4da : 0xffa0a6ae);
		}
	}
	/* au-delà de la zone des onglets (débordement) : fond de la barre */
	gfx_rect(L.avail_x1, 0, (float)win_w, bar_h - 1.0f, 0xff222427);
	/* bouton + */
	{
		int pp = (int)lround(19 * ui);
		TextTex *pt = text_get("+", pp, 0);
		float b0 = L.top + 2 * ui, b1 = bar_h - 3 * ui;
		if (hover == HIT_PLUS) gfx_rect(L.plus_x0, b0, L.plus_x1, b1, 0xff3a3d42);
		draw_text("+", pp, 0, floorf((L.plus_x0 + L.plus_x1 - pt->w) / 2), floorf((b0 + b1 - pt->h) / 2), 0xffc8ccd2);
	}
	/* bouton « ouvrir avec » */
	ensure_icons();
	{
		float b0 = 4 * ui, b1 = bar_h - 4 * ui;
		int on = T && T->path && T->doc;
		unsigned col = on ? (hover == HIT_OPENWITH ? 0xffffffff : 0xffc8ccd2) : 0x60c8ccd2;
		if (hover == HIT_OPENWITH && on) gfx_rect(L.ow_x0 + 2 * ui, b0, L.ow_x0 + L.btn_w - 2 * ui, b1, 0xff3a3d42);
		gfx_rect(L.ow_x0 + L.btn_w + 2 * ui, 9 * ui, L.ow_x0 + L.btn_w + 3 * ui, bar_h - 9 * ui, 0xff3a3d42);   /* séparateur */
		if (icon_open) {
			int iw = (int)lround(18 * ui);
			float ix = floorf(L.ow_x0 + (L.btn_w - iw) / 2), iy = floorf((bar_h - iw) / 2.0f);
			gfx_image(icon_open, 0, 0, (float)iw, (float)iw, ix, iy, ix + iw, iy + iw, col);
		}
	}
	/* bouton « propriétés du document » : un « i » dans un cercle */
	{
		float b0 = 4 * ui, b1 = bar_h - 4 * ui, cx = floorf(L.pr_x0 + L.btn_w / 2) + 0.5f, cy = floorf(bar_h / 2.0f) + 0.5f;
		float r = 8 * ui, lw = 1.5f * ui;
		int on = has_doc(), k;
		unsigned col = on ? (hover == HIT_PROPS || show_props ? 0xffffffff : 0xffc8ccd2) : 0x60c8ccd2;
		if ((hover == HIT_PROPS || show_props) && on) gfx_rect(L.pr_x0 + 2 * ui, b0, L.pr_x0 + L.btn_w - 2 * ui, b1, 0xff3a3d42);
		for (k = 0; k < 32; k++) {
			float a0 = k * 6.2831853f / 32, a1 = (k + 1) * 6.2831853f / 32;
			line_quad(cx + r * cosf(a0), cy + r * sinf(a0), cx + r * cosf(a1), cy + r * sinf(a1), lw, col);
		}
		gfx_rect(cx - 0.9f * ui, cy - 1.5f * ui, cx + 0.9f * ui, cy + 4.5f * ui, col);    /* jambage */
		gfx_rect(cx - 0.9f * ui, cy - 4.8f * ui, cx + 0.9f * ui, cy - 3.0f * ui, col);    /* point */
	}
	/* bouton « affichage » (une / deux pages, continu / page par page) */
	{
		float b0 = 4 * ui, b1 = bar_h - 4 * ui;
		unsigned col = hover == HIT_VIEW ? 0xffffffff : 0xffc8ccd2;
		if (hover == HIT_VIEW) gfx_rect(L.vm_x0 + 2 * ui, b0, L.vm_x0 + L.btn_w - 2 * ui, b1, 0xff3a3d42);
		if (icon_view) {
			int iw = (int)lround(18 * ui);
			float ix = floorf(L.vm_x0 + (L.btn_w - iw) / 2), iy = floorf((bar_h - iw) / 2.0f);
			gfx_image(icon_view, 0, 0, (float)iw, (float)iw, ix, iy, ix + iw, iy + iw, col);
		}
	}
	/* boutons de rotation */
	for (i = 0; i < 2; i++) {
		float bx = i == 0 ? L.ccw_x0 : L.cw_x0, b0 = 4 * ui, b1 = bar_h - 4 * ui;
		int h = i == 0 ? HIT_ROT_CCW : HIT_ROT_CW;
		unsigned col = has_doc() ? (hover == h ? 0xffffffff : 0xffc8ccd2) : 0x60c8ccd2;
		if (hover == h && has_doc()) gfx_rect(bx + 2 * ui, b0, bx + L.btn_w - 2 * ui, b1, 0xff3a3d42);
		if (icon_rot[i]) {
			float ix = floorf(bx + (L.btn_w - icon_w) / 2), iy = floorf((bar_h - icon_w) / 2.0f);
			gfx_image(icon_rot[i], 0, 0, (float)icon_w, (float)icon_w, ix, iy, ix + icon_w, iy + icon_w, col);
		}
	}
}

static void draw_tooltip(void)
{
	char buf[1100];
	const char *s = NULL;
	BarLayout L;
	float x, w, h, pad = 7 * ui;
	int px = (int)lround(12 * ui);
	TextTex *tt;
	if (hover == HIT_NONE || drag || platform_time() - hover_since < 0.5) return;
	bar_layout(&L);
	switch (hover) {
	case HIT_PLUS: s = "Nouvel onglet : fichiers r\xc3\xa9""cents  (Ctrl+T)"; x = L.plus_x0; break;
	case HIT_OPENWITH: s = "Ouvrir avec un autre logiciel  (Ctrl+Maj+O)"; x = L.ow_x0; break;
	case HIT_PROPS: s = "Propri\xc3\xa9t\xc3\xa9s du document : auteur, logiciel, polices, calques, dimensions des pages  (Ctrl+D)"; x = L.pr_x0; break;
	case HIT_VIEW: s = "Affichage : une ou deux pages, continu ou page par page  (D, Maj+D, C)"; x = L.vm_x0; break;
	case HIT_ROT_CCW: s = "Rotation antihoraire  (Maj+R)"; x = L.ccw_x0; break;
	case HIT_ROT_CW: s = "Rotation horaire  (R)"; x = L.cw_x0; break;
	default:
		if (hover >= HIT_CLOSE && hover - HIT_CLOSE < ntabs) {
			s = "Fermer l'onglet  (Ctrl+W)";
			x = tab_x(&L, hover - HIT_CLOSE) + L.tab_w - 30 * ui;
		} else if (hover >= HIT_TAB && hover - HIT_TAB < ntabs) {
			snprintf(buf, sizeof buf, "%s", tabs[hover - HIT_TAB]->path ? tabs[hover - HIT_TAB]->path : "Fichiers r\xc3\xa9""cemment ouverts");
			s = buf;
			x = tab_x(&L, hover - HIT_TAB);
		} else return;
	}
	tt = text_get(s, px, 0);
	w = tt->w + 2 * pad;
	h = tt->h + pad;
	if (x + w > win_w - 4) x = win_w - 4 - w;
	if (x < 4) x = 4;
	gfx_rect(x, bar_h + 4 * ui, x + w, bar_h + 4 * ui + h, 0xf0101113);
	draw_text(s, px, 0, x + pad, bar_h + 4 * ui + pad / 2, 0xffe6e8eb);
}

/* ---------- dessin de la vue ---------- */

static int vbar(float *x0, float *y0, float *x1, float *y1, float *t0, float *t1)
{
	float len, th;
	if (!has_doc() || T->ch <= vh) return 0;
	*x0 = (float)(vw - sbw); *x1 = (float)vw;
	*y0 = 0; *y1 = (float)(vh - (T->cw > vw ? sbw : 0));
	len = *y1 - *y0;
	th = fmaxf(len * (float)(vh / T->ch), 40 * ui);
	*t0 = *y0 + (float)(T->sy / (T->ch - vh)) * (len - th);
	*t1 = *t0 + th;
	return 1;
}

static int hbar(float *x0, float *y0, float *x1, float *y1, float *t0, float *t1)
{
	float len, th;
	if (!has_doc() || T->cw <= vw) return 0;
	*y0 = (float)(vh - sbw); *y1 = (float)vh;
	*x0 = 0; *x1 = (float)(vw - (T->ch > vh ? sbw : 0));
	len = *x1 - *x0;
	th = fmaxf(len * (float)(vw / T->cw), 40 * ui);
	*t0 = *x0 + (float)(T->sx / (T->cw - vw)) * (len - th);
	*t1 = *t0 + th;
	return 1;
}

static int fb_R;

static int cmp_fallback(const void *a, const void *b)
{
	const Job *x = *(Job *const *)a, *y = *(Job *const *)b;
	int dx = x->level == PREVIEW_LEVEL ? INT_MAX : abs(x->level - fb_R);
	int dy = y->level == PREVIEW_LEVEL ? INT_MAX : abs(y->level - fb_R);
	return dx > dy ? -1 : dx < dy;
}

/* dessine une tuile (de n'importe quel niveau) à sa place à l'écran */
static int tile_rect(Tab *t, Page *p, Job *f, float X, float Y, float *x0, float *y0, float *x1, float *y1)
{
	if (f->level == PREVIEW_LEVEL) {
		*x0 = X; *y0 = Y; *x1 = X + p->pw; *y1 = Y + p->ph;
	} else if (f->level == t->level) {   /* niveau affiché : au pixel près */
		*x0 = X + (f->rect.x0 - p->pbox.x0);
		*y0 = Y + (f->rect.y0 - p->pbox.y0);
		*x1 = *x0 + (f->rect.x1 - f->rect.x0);
		*y1 = *y0 + (f->rect.y1 - f->rect.y0);
	} else {                             /* autre niveau : la carte graphique met à l'échelle */
		double r = t->scale / f->scale;
		*x0 = X + (float)(f->rect.x0 * r - p->pbox.x0);
		*y0 = Y + (float)(f->rect.y0 * r - p->pbox.y0);
		*x1 = X + (float)(f->rect.x1 * r - p->pbox.x0);
		*y1 = Y + (float)(f->rect.y1 * r - p->pbox.y0);
	}
	return !(*x1 < 0 || *y1 < 0 || *x0 > vw || *y0 > vh);
}

static void draw_tile(Tab *t, Page *p, Job *f, float X, float Y)
{
	float x0, y0, x1, y1;
	if (!tile_rect(t, p, f, X, Y, &x0, &y0, &x1, &y1)) return;
	if (f->fmt == PK_FLAT) { gfx_rect(x0, y0, x1, y1, f->flat); return; }   /* tuile unie : pas de texture */
	if (!f->tex) return;
	tex_touch(f);
	gfx_image(f->tex, 0, 0, (float)(f->rect.x1 - f->rect.x0), (float)(f->rect.y1 - f->rect.y0), x0, y0, x1, y1, 0);
}

static void draw_pages(void)
{
	static Job **fb;
	static int fbcap;
	Tab *t = T;
	int first, last, i, R = render_level(T, T->level);
	double fx = floor(t->sx), fy = floor(t->sy);
	visible_range(&first, &last);
	for (i = first; i <= last; i++) {
		Page *p = &t->pages[i];
		float X = (float)(p->left - fx), Y = (float)(p->top - fy);
		int a0, b0, a1, b1, tx, ty, complete = 1, drawn = 0;
		gfx_rect(X - 1, Y - 1, X + p->pw + 1, Y + p->ph + 1, 0xff1e2023);
		gfx_rect(X, Y, X + p->pw, Y + p->ph, 0xffffffff);
		if (!tiles_for(t, p, R, 0, 0, &a0, &b0, &a1, &b1)) continue;
		/* les tuiles visibles déjà calculées reçoivent leur texture maintenant */
		for (ty = b0; ty <= b1; ty++)
			for (tx = a0; tx <= a1; tx++) {
				Job *j = hfind(t, i, R, tx, ty);
				if (!j || j->state != J_READY) { complete = 0; st_wait_render++; }
				else if (!promote(j, 0)) { complete = 0; st_wait_tex++; }
			}
		if (!complete) {
			/* repli : aperçu et tuiles d'autres niveaux, étirés par la carte graphique,
			   du plus éloigné au plus proche du niveau voulu (le plus fidèle par-dessus) */
			int n = 0, k, best = INT_MAX, bestL = 0;
			float x0, y0, x1, y1;
			Job *j;
			for (j = p->ready; j; j = j->pnext) {
				if (j->level == R || !tile_rect(t, p, j, X, Y, &x0, &y0, &x1, &y1)) continue;
				if (j->level == PREVIEW_LEVEL) promote(j, 1);
				else if (!drawable(j) && !j->notex && abs(j->level - R) < best) { best = abs(j->level - R); bestL = j->level; }
				if (n == fbcap) { fbcap = fbcap ? fbcap * 2 : 64; fb = realloc(fb, fbcap * sizeof *fb); }
				fb[n++] = j;
			}
			/* tuiles calculées du niveau le plus proche, pas encore en texture : envoyées s'il reste du temps */
			if (best != INT_MAX)
				for (k = 0; k < n; k++)
					if (fb[k]->level == bestL && !fb[k]->notex && !promote(fb[k], 0)) break;
			fb_R = R;
			if (n > 1) qsort(fb, n, sizeof *fb, cmp_fallback);
			for (k = 0; k < n; k++)
				if (drawable(fb[k])) { draw_tile(t, p, fb[k], X, Y); drawn = 1; }
		}
		for (ty = b0; ty <= b1; ty++)
			for (tx = a0; tx <= a1; tx++) {
				Job *j = hfind(t, i, R, tx, ty);
				if (j && j->state == J_READY && drawable(j)) {
					draw_tile(t, p, j, X, Y);
					drawn = 1;
				}
			}
		/* résultats de la recherche : jaune, le résultat courant en orange */
		if (find_active() && p->fgen == find_gen && p->nfq > 0) {
			fz_matrix m = view_ctm(t->rot, t->scale);
			int q;
			for (q = 0; q < p->nfq; q++) {
				fz_quad v = fz_transform_quad(p->fq[q], m);
				float xy[8];
				int cur = i == find_page && p->fmark[q] == find_hit;
				xy[0] = X + v.ul.x - p->pbox.x0; xy[1] = Y + v.ul.y - p->pbox.y0;
				xy[2] = X + v.ur.x - p->pbox.x0; xy[3] = Y + v.ur.y - p->pbox.y0;
				xy[4] = X + v.lr.x - p->pbox.x0; xy[5] = Y + v.lr.y - p->pbox.y0;
				xy[6] = X + v.ll.x - p->pbox.x0; xy[7] = Y + v.ll.y - p->pbox.y0;
				gfx_quad(xy, cur ? 0x99ff6a00 : 0x66ffd000);
			}
			/* résultat courant trop petit pour être vu (vue d'ensemble) : cerclé */
			if (i == find_page) {
				float a0, b0, a1, b1, r = 14 * ui, lw = 2 * ui;
				if (find_hit_rect(i, find_hit, &a0, &b0, &a1, &b1) && fminf(a1 - a0, b1 - b0) < 12 * ui) {
					float cx = (a0 + a1) / 2, cy = (b0 + b1) / 2;
					a0 = fminf(a0 - 3 * ui, cx - r); a1 = fmaxf(a1 + 3 * ui, cx + r);
					b0 = fminf(b0 - 3 * ui, cy - r); b1 = fmaxf(b1 + 3 * ui, cy + r);
					gfx_rect(a0, b0, a1, b0 + lw, 0xffff6a00);
					gfx_rect(a0, b1 - lw, a1, b1, 0xffff6a00);
					gfx_rect(a0, b0 + lw, a0 + lw, b1 - lw, 0xffff6a00);
					gfx_rect(a1 - lw, b0 + lw, a1, b1 - lw, 0xffff6a00);
				}
			}
		}
		/* texte sélectionné : surlignage bleu translucide (les quadrilatères suivent les textes inclinés) */
		if (sel_on && sel_tab == t && sel_page == i && nselq > 0) {
			fz_matrix m = view_ctm(t->rot, t->scale);
			int q;
			for (q = 0; q < nselq; q++) {
				fz_quad v = fz_transform_quad(selq[q], m);
				float xy[8];
				xy[0] = X + v.ul.x - p->pbox.x0; xy[1] = Y + v.ul.y - p->pbox.y0;
				xy[2] = X + v.ur.x - p->pbox.x0; xy[3] = Y + v.ur.y - p->pbox.y0;
				xy[4] = X + v.lr.x - p->pbox.x0; xy[5] = Y + v.lr.y - p->pbox.y0;
				xy[6] = X + v.ll.x - p->pbox.x0; xy[7] = Y + v.ll.y - p->pbox.y0;
				gfx_quad(xy, 0x5a2f7fe0);
			}
		}
		if (p->pw > 160 * ui && p->ph > 40 * ui) {
			const char *msg = NULL;
			if (p->lstate == L_ERROR) msg = "Page illisible";
			else if (!drawn) msg = "Chargement\xe2\x80\xa6";
			if (msg) {
				int px = (int)(14 * ui), w = text_width(msg, px, 0);
				float tx0 = X + p->pw / 2.0f - w / 2.0f, ty0 = fmaxf(Y, 0) + fminf(p->ph, (float)vh) / 2.0f - px;
				draw_text(msg, px, 0, tx0, ty0, 0xff8a8f96);
			}
		}
	}
}

static const char *help_lines[][2] = {
	{ "Nouvel onglet (fichiers r\xc3\xa9""cents)", "Ctrl+T  ou bouton +" },
	{ "Ouvrir un fichier", "Ctrl+O  ou glisser-d\xc3\xa9poser" },
	{ "Onglet suivant / pr\xc3\xa9""c\xc3\xa9""dent", "Ctrl+Tab / Ctrl+Maj+Tab" },
	{ "Fermer l'onglet", "Ctrl+W  ou clic molette sur l'onglet" },
	{ "Rouvrir l'onglet ferm\xc3\xa9", "Ctrl+Maj+T" },
	{ "Ouvrir avec un autre logiciel", "Ctrl+Maj+O  ou bouton en haut \xc3\xa0 droite" },
	{ "D\xc3\xa9""filer", "Molette, fl\xc3\xa8""ches, Espace" },
	{ "Zoomer / d\xc3\xa9zoomer", "Ctrl+Molette,  +  /  -" },
	{ "Zoom sur une zone", "Clic droit + glisser" },
	{ "D\xc3\xa9placer la vue", "Clic gauche + glisser (hors du texte)" },
	{ "S\xc3\xa9lectionner du texte", "Clic gauche + glisser sur le texte, double-clic : un mot" },
	{ "Copier / tout s\xc3\xa9lectionner (page)", "Ctrl+C  /  Ctrl+A" },
	{ "Rechercher du texte", "Ctrl+F, puis Entr\xc3\xa9""e / Maj+Entr\xc3\xa9""e (ou F3)" },
	{ "D\xc3\xa9""filement automatique", "Maintenir le clic molette, viser la direction" },
	{ "Page enti\xc3\xa8re / pleine largeur", "F (Ctrl+0)  /  L (Ctrl+2)" },
	{ "Taille r\xc3\xa9""elle (100 %)", "Ctrl+1" },
	{ "Page pr\xc3\xa9""c\xc3\xa9""dente / suivante", "Pg.Pr\xc3\xa9""c / Pg.Suiv" },
	{ "Premi\xc3\xa8re / derni\xc3\xa8re page", "D\xc3\xa9""but / Fin" },
	{ "Aller \xc3\xa0 la page", "Ctrl+G  ou taper le num\xc3\xa9ro" },
	{ "Suivre un lien / revenir", "Clic sur le lien  /  Alt+\xe2\x86\x90  ou Retour arri\xc3\xa8re" },
	{ "Deux pages / page de garde s\xc3\xa9par\xc3\xa9""e", "D  /  Maj+D  (ou bouton en haut \xc3\xa0 droite)" },
	{ "Continu ou page par page", "C" },
	{ "Rotation horaire", "R,  Ctrl+Maj++  ou bouton en haut \xc3\xa0 droite" },
	{ "Rotation antihoraire", "Maj+R,  Ctrl+Maj+-  ou bouton" },
	{ "Molette = zoom ou d\xc3\xa9""filement", "M" },
	{ "Recharger le fichier", "F5" },
	{ "Plein \xc3\xa9""cran", "F11" },
	{ "Propri\xc3\xa9t\xc3\xa9s du document, dimensions des pages", "Ctrl+D  ou bouton (i)" },
	{ "Quitter", "Ctrl+Q" },
};

static void draw_help(void)
{
	int n = (int)(sizeof help_lines / sizeof help_lines[0]), i;
	int px = (int)(14 * ui), lh = (int)(px * 1.7f), pad = (int)(20 * ui);
	int w0 = 0, w1 = 0, title = (int)(18 * ui);
	float x0, y0, w, h;
	for (i = 0; i < n; i++) {
		int a = text_width(help_lines[i][0], px, 0), b = text_width(help_lines[i][1], px, 1);
		if (a > w0) w0 = a;
		if (b > w1) w1 = b;
	}
	char memline[200];
	size_t lists = 0;
	for (i = 0; i < ntabs; i++) lists += tabs[i]->list_bytes;
	/* où part la mémoire (utile pour un diagnostic sans avoir à transmettre le fichier) */
	snprintf(memline, sizeof memline, "M\xc3\xa9moire \xe2\x80\x94 images calcul\xc3\xa9""es : %.0f Mo  \xc2\xb7  textures : %.0f Mo  \xc2\xb7  pages analys\xc3\xa9""es : %.0f Mo",
			pk_total / 1048576.0, gpu_real / 1048576.0, lists / 1048576.0);
	w = (float)(w0 + w1 + 3 * pad);
	h = (float)(n * lh + 2 * pad + title * 2 + lh);
	x0 = floorf((vw - w) / 2);
	y0 = fmaxf(4, floorf((vh - h) / 2));
	gfx_rect(0, 0, (float)vw, (float)vh, 0x60000000);
	gfx_rect(x0, y0, x0 + w, y0 + h, 0xf0202226);
	gfx_rect(x0, y0, x0 + w, y0 + 2 * ui, 0xff4a90d9);
	draw_text("Lire \xe2\x80\x94 raccourcis", title, 1, x0 + pad, y0 + pad * 0.8f, 0xffffffff);
	for (i = 0; i < n; i++) {
		float y = y0 + pad + title * 2 + i * lh;
		draw_text(help_lines[i][0], px, 0, x0 + pad, y, 0xffc9ccd1);
		draw_text(help_lines[i][1], px, 1, x0 + 2 * pad + w0, y, 0xffffffff);
	}
	draw_text(memline, px - 1, 0, x0 + pad, y0 + pad + title * 2 + n * lh + lh * 0.35f, 0xff8a9099);
}


/* ---------- propriétés du document (Ctrl+D) ---------- */

/* nom de format normalisé d'une page (dimensions en mm, dans n'importe quel sens) : ISO A,
   formats allongés ISO 5457 des plans (A3×3…), formats US ; NULL si aucun ne correspond */
static const char *paper_name(double w, double h)
{
	static const struct { const char *n; double a, b; } f[] = {
		{ "A6", 105, 148 }, { "A5", 148, 210 }, { "A4", 210, 297 }, { "A3", 297, 420 },
		{ "A2", 420, 594 }, { "A1", 594, 841 }, { "A0", 841, 1189 }, { "2A0", 1189, 1682 },
		{ "4A0", 1682, 2378 },
		{ "A4\xc3\x97""3", 297, 630 }, { "A4\xc3\x97""4", 297, 841 }, { "A4\xc3\x97""5", 297, 1051 },
		{ "A3\xc3\x97""3", 420, 891 }, { "A3\xc3\x97""4", 420, 1189 },
		{ "A2\xc3\x97""3", 594, 1261 }, { "A2\xc3\x97""4", 594, 1682 }, { "A2\xc3\x97""5", 594, 2102 },
		{ "A1\xc3\x97""3", 841, 1783 }, { "A1\xc3\x97""4", 841, 2378 }, { "A0\xc3\x97""3", 1189, 2523 },
		{ "Letter", 215.9, 279.4 }, { "Legal", 215.9, 355.6 }, { "Tabloid", 279.4, 431.8 },
		{ "ANSI C", 431.8, 558.8 }, { "ANSI D", 558.8, 863.6 }, { "ANSI E", 863.6, 1117.6 },
	};
	double a = fmin(w, h), b = fmax(w, h);
	int i;
	for (i = 0; i < (int)(sizeof f / sizeof f[0]); i++) {
		double tol = fmax(2.0, f[i].b * 0.005);
		if (fabs(a - f[i].a) <= tol && fabs(b - f[i].b) <= tol) return f[i].n;
	}
	return NULL;
}

/* nombre en mm, à la française : « 841 », « 215,9 » */
static void fmt_mm(double v, char *buf, size_t n)
{
	double r = floor(v * 10 + 0.5) / 10;
	if (fabs(r - floor(r + 0.5)) < 0.05) snprintf(buf, n, "%.0f", r);
	else { snprintf(buf, n, "%.1f", r); if (strchr(buf, '.')) *strchr(buf, '.') = ','; }
}

/* « 841 × 1189 mm   A0 paysage » */
static void page_size_text(const Page *p, char *buf, size_t n)
{
	double w = (p->bounds.x1 - p->bounds.x0) * 25.4 / 72, h = (p->bounds.y1 - p->bounds.y0) * 25.4 / 72;
	char a[24], b[24];
	const char *name = paper_name(w, h);
	const char *orient = fabs(w - h) < 1 ? "" : w > h ? " paysage" : " portrait";
	fmt_mm(w, a, sizeof a);
	fmt_mm(h, b, sizeof b);
	/* tabulation : colonne du nom de format dans le panneau */
	if (name) snprintf(buf, n, "%s \xc3\x97 %s mm\t%s%s", a, b, name, orient);
	else snprintf(buf, n, "%s \xc3\x97 %s mm\t%s", a, b, orient[0] ? orient + 1 : "");
}

/* « 21 Mai 2024 » serait plus joli, mais un format numérique se relit et se copie mieux */
static void fmt_pdf_date(const char *d, char *buf, size_t n)
{
	int Y, M, D, h = 0, m = 0, sec = 0;
	if (!strncmp(d, "D:", 2)) d += 2;
	if (sscanf(d, "%4d%2d%2d%2d%2d%2d", &Y, &M, &D, &h, &m, &sec) >= 3 && M >= 1 && M <= 12 && D >= 1 && D <= 31)
		snprintf(buf, n, "%02d/%02d/%04d  %02d:%02d", D, M, Y, h, m);
	else
		snprintf(buf, n, "%s", d);
}

static void fmt_bytes(long long v, char *buf, size_t n)
{
	char num[40], grp[60];
	int len, i, j = 0;
	if (v < 1024 * 1024) snprintf(num, sizeof num, "%.0f Ko", v / 1024.0);
	else if (v < 1024LL * 1024 * 1024) snprintf(num, sizeof num, "%.1f Mo", v / 1048576.0);
	else snprintf(num, sizeof num, "%.2f Go", v / 1073741824.0);
	if (strchr(num, '.')) *strchr(num, '.') = ',';
	snprintf(grp, sizeof grp, "%lld", v);
	len = (int)strlen(grp);
	{
		char g[80];
		for (i = 0; i < len; i++) {
			if (i && (len - i) % 3 == 0) g[j++] = ' ';
			g[j++] = grp[i];
		}
		g[j] = 0;
		snprintf(buf, n, "%s  (%s octets)", num, g);
	}
}

static PropLine *plines;
static int nplines, plines_cap;

static void pl_add(int kind, const char *label, const char *value)
{
	PropLine *l;
	if (nplines == plines_cap) {
		plines_cap = plines_cap ? plines_cap * 2 : 64;
		plines = realloc(plines, plines_cap * sizeof *plines);
	}
	l = &plines[nplines++];
	l->kind = kind;
	snprintf(l->label, sizeof l->label, "%s", label);
	snprintf(l->value, sizeof l->value, "%s", value ? value : "");
}

/* date d'enregistrement du fichier (valeur de platform_file_info) en heure locale */
static void fmt_file_time(long long mt, char *buf, size_t n)
{
	time_t sec;
	struct tm *tm;
#ifdef _WIN32
	sec = (time_t)((mt - 116444736000000000LL) / 10000000);   /* FILETIME : 100 ns depuis 1601 */
#else
	sec = (time_t)(mt / 1000000000LL);
#endif
	buf[0] = 0;
	if (mt <= 0 || !(tm = localtime(&sec))) return;
	snprintf(buf, n, "%02d/%02d/%04d  %02d:%02d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900, tm->tm_hour, tm->tm_min);
}

static void xp_add(Tab *t, int kind, const char *label, const char *value)
{
	PropLine *l;
	if (t->nxprops == t->xprops_cap) {
		t->xprops_cap = t->xprops_cap ? t->xprops_cap * 2 : 32;
		t->xprops = realloc(t->xprops, t->xprops_cap * sizeof *t->xprops);
	}
	l = &t->xprops[t->nxprops++];
	l->kind = kind;
	snprintf(l->label, sizeof l->label, "%s", label);
	snprintf(l->value, sizeof l->value, "%s", value ? value : "");
}

/* Analyse des ressources (polices, images) : chaque objet n'est vu qu'une fois */
typedef struct {
	pdf_document *pdf;
	unsigned char *seen;
	int nseen;
	char **fonts;                 /* « Nom » ou « Nom  (non incorporée) », sans doublon */
	int nfonts, fonts_cap, images, missing;
	double deadline;
	int partial;
} Scan;

static int scan_seen(Scan *sc, pdf_obj *o)
{
	int num = pdf_to_num(ctx, o);
	if (num <= 0 || num >= sc->nseen) return 0;
	if (sc->seen[num]) return 1;
	sc->seen[num] = 1;
	return 0;
}

static int font_embedded(pdf_obj *f)
{
	pdf_obj *fd = pdf_dict_get(ctx, f, PDF_NAME(FontDescriptor));
	if (!fd) {
		pdf_obj *df = pdf_array_get(ctx, pdf_dict_get(ctx, f, PDF_NAME(DescendantFonts)), 0);
		fd = pdf_dict_get(ctx, df, PDF_NAME(FontDescriptor));
	}
	if (pdf_name_eq(ctx, pdf_dict_get(ctx, f, PDF_NAME(Subtype)), PDF_NAME(Type3))) return 1;
	return pdf_dict_get(ctx, fd, PDF_NAME(FontFile)) || pdf_dict_get(ctx, fd, PDF_NAME(FontFile2)) ||
		pdf_dict_get(ctx, fd, PDF_NAME(FontFile3));
}

static void scan_font(Scan *sc, pdf_obj *f)
{
	const char *name = pdf_dict_get_name(ctx, f, PDF_NAME(BaseFont));
	char buf[200];
	int i, emb;
	if (scan_seen(sc, f)) return;
	if (!name || !*name) name = pdf_name_eq(ctx, pdf_dict_get(ctx, f, PDF_NAME(Subtype)), PDF_NAME(Type3)) ? "Type 3" : "(sans nom)";
	if (strlen(name) > 7 && name[6] == '+') name += 7;   /* préfixe de sous-ensemble « ABCDEF+ » */
	emb = font_embedded(f);
	snprintf(buf, sizeof buf, "%s%s", name, emb ? "" : "    (non incorpor\xc3\xa9""e)");
	for (i = 0; i < sc->nfonts; i++) if (!strcmp(sc->fonts[i], buf)) return;
	if (!emb) sc->missing++;
	if (sc->nfonts == sc->fonts_cap) {
		sc->fonts_cap = sc->fonts_cap ? sc->fonts_cap * 2 : 16;
		sc->fonts = realloc(sc->fonts, sc->fonts_cap * sizeof *sc->fonts);
	}
	sc->fonts[sc->nfonts++] = strdup(buf);
}

static void scan_resources(Scan *sc, pdf_obj *res, int depth)
{
	pdf_obj *d;
	int i, n;
	if (!res || depth > 6 || scan_seen(sc, res)) return;
	d = pdf_dict_get(ctx, res, PDF_NAME(Font));
	n = pdf_dict_len(ctx, d);
	for (i = 0; i < n; i++) scan_font(sc, pdf_dict_get_val(ctx, d, i));
	d = pdf_dict_get(ctx, res, PDF_NAME(XObject));
	n = pdf_dict_len(ctx, d);
	for (i = 0; i < n; i++) {
		pdf_obj *x = pdf_dict_get_val(ctx, d, i);
		pdf_obj *st;
		if (scan_seen(sc, x)) continue;
		st = pdf_dict_get(ctx, x, PDF_NAME(Subtype));
		if (pdf_name_eq(ctx, st, PDF_NAME(Image))) sc->images++;
		else if (pdf_name_eq(ctx, st, PDF_NAME(Form))) scan_resources(sc, pdf_dict_get(ctx, x, PDF_NAME(Resources)), depth + 1);
	}
}

static int count_outline(Scan *sc, pdf_obj *o, int depth)
{
	int n = 0;
	while (o && depth < 50 && n < 100000 && !scan_seen(sc, o)) {
		n += 1 + count_outline(sc, pdf_dict_get(ctx, o, PDF_NAME(First)), depth + 1);
		o = pdf_dict_get(ctx, o, PDF_NAME(Next));
	}
	return n;
}

static int count_fields(Scan *sc, pdf_obj *arr, int depth)
{
	int i, n = 0, len = pdf_array_len(ctx, arr);
	for (i = 0; i < len && depth < 30; i++) {
		pdf_obj *f = pdf_array_get(ctx, arr, i), *kids;
		if (scan_seen(sc, f)) continue;
		kids = pdf_dict_get(ctx, f, PDF_NAME(Kids));
		/* un champ dont les enfants n'ont pas de nom propre (simples widgets) compte pour un */
		if (kids && pdf_dict_get(ctx, pdf_array_get(ctx, kids, 0), PDF_NAME(T))) n += count_fields(sc, kids, depth + 1);
		else n++;
	}
	return n;
}

static int count_name_tree(Scan *sc, pdf_obj *node, int depth)
{
	int i, n = pdf_array_len(ctx, pdf_dict_get(ctx, node, PDF_NAME(Names))) / 2;
	pdf_obj *kids = pdf_dict_get(ctx, node, PDF_NAME(Kids));
	for (i = 0; i < pdf_array_len(ctx, kids) && depth < 30; i++) {
		pdf_obj *k = pdf_array_get(ctx, kids, i);
		if (!scan_seen(sc, k)) n += count_name_tree(sc, k, depth + 1);
	}
	return n;
}

/* valeur d'une propriété XMP « pdfaid:part » : attribut (part="2") ou élément (<pdfaid:part>2</…>) */
static int xmp_value(const char *x, size_t len, const char *key, char *out, size_t n)
{
	const char *p = x, *end = x + len;
	size_t kl = strlen(key);
	while (p + kl < end && (p = memchr(p, key[0], end - p - kl)) != NULL) {
		if (!memcmp(p, key, kl)) {
			const char *q = p + kl;
			size_t k = 0;
			while (q < end && (*q == ' ' || *q == '=' || *q == '"' || *q == '\'' || *q == '>')) q++;
			while (q < end && k + 1 < n && *q != '"' && *q != '\'' && *q != '<' && *q != ' ') out[k++] = *q++;
			out[k] = 0;
			if (k) return 1;
		}
		p++;
	}
	return 0;
}

static void add_yes_no(Tab *t, const char *label, int yes, const char *yes_s, const char *no_s)
{
	xp_add(t, PL_KV, label, yes ? yes_s : no_s);
}

/* Propriétés techniques, analysées à la première ouverture du panneau, avec une instance du
   fichier à part (celle de l'onglet appartient aux threads de rendu) et une limite de temps. */
static void props_scan(Tab *t)
{
	fz_document *d;
	pdf_document *pdf;
	Scan sc;
	char buf[700];
	int i, n;
	if (t->xscanned) return;
	t->xscanned = 1;
	memset(&sc, 0, sizeof sc);
	d = open_extra(ctx, t->path, t->password, t->npages);
	pdf = d ? pdf_specifics(ctx, d) : NULL;
	if (!pdf) {
		xp_add(t, PL_HEAD, "Technique", NULL);
		if (t->info[INFO_FORMAT]) xp_add(t, PL_KV, "Format", t->info[INFO_FORMAT]);
		if (!d) xp_add(t, PL_KV, "Analyse", "fichier illisible (modifi\xc3\xa9 ou d\xc3\xa9plac\xc3\xa9 depuis l'ouverture ?)");
		fz_drop_document(ctx, d);
		return;
	}
	sc.pdf = pdf;
	sc.deadline = platform_time() + 1.5;
	fz_try(ctx) {
		pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, pdf), PDF_NAME(Root)), *o;
		int annots = 0, rotated = 0, nlayers, sig = 0;
		char part[16], conf[16];
		sc.nseen = pdf_xref_len(ctx, pdf) + 1;
		sc.seen = calloc(sc.nseen, 1);
		xp_add(t, PL_HEAD, "Technique", NULL);
		snprintf(buf, sizeof buf, "PDF %d.%d", pdf_version(ctx, pdf) / 10, pdf_version(ctx, pdf) % 10);
		xp_add(t, PL_KV, "Version", buf);
		/* normes : PDF/A (métadonnées XMP), PDF/X (dictionnaire Info) */
		buf[0] = 0;
		o = pdf_dict_get(ctx, root, PDF_NAME(Metadata));
		if (pdf_is_stream(ctx, o)) {
			fz_buffer *xb = NULL;
			fz_try(ctx) {
				unsigned char *data;
				size_t len;
				xb = pdf_load_stream(ctx, o);
				len = fz_buffer_storage(ctx, xb, &data);
				if (xmp_value((const char *)data, len, "pdfaid:part", part, sizeof part)) {
					if (!xmp_value((const char *)data, len, "pdfaid:conformance", conf, sizeof conf)) conf[0] = 0;
					snprintf(buf, sizeof buf, "PDF/A-%s%s", part, conf);
					for (i = 0; buf[i]; i++) if (buf[i] >= 'A' + 32 && buf[i] <= 'z') buf[i] -= 32;
				}
			}
			fz_always(ctx) fz_drop_buffer(ctx, xb);
			fz_catch(ctx) {}
		}
		{
			const char *x = pdf_to_text_string(ctx, pdf_dict_gets(ctx, pdf_dict_get(ctx, pdf_trailer(ctx, pdf), PDF_NAME(Info)), "GTS_PDFXVersion"));
			if (x && *x) snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "%s%s", buf[0] ? ", " : "", x);
		}
		if (buf[0]) xp_add(t, PL_KV, "Norme", buf);
		{
			const char *lang = pdf_dict_get_text_string(ctx, root, PDF_NAME(Lang));
			if (lang && *lang) xp_add(t, PL_KV, "Langue", lang);
		}
		add_yes_no(t, "Affichage web rapide", pdf_doc_was_linearized(ctx, pdf), "oui (lin\xc3\xa9""aris\xc3\xa9)", "non");
		add_yes_no(t, "Structure (balis\xc3\xa9)", pdf_to_bool(ctx, pdf_dict_getp(ctx, root, "MarkInfo/Marked")),
				"oui (accessible)", "non");
		if (pdf_was_repaired(ctx, pdf)) xp_add(t, PL_KV, "\xc3\x89tat", "fichier ab\xc3\xaem\xc3\xa9, r\xc3\xa9par\xc3\xa9 \xc3\xa0 l'ouverture");
		/* pages : ressources (polices, images), annotations, rotations */
		pdf_load_page_tree(ctx, pdf);
		for (i = 0; i < t->npages; i++) {
			pdf_obj *pg = pdf_lookup_page_obj(ctx, pdf, i);
			if (platform_time() > sc.deadline) { sc.partial = 1; break; }
			annots += pdf_array_len(ctx, pdf_dict_get(ctx, pg, PDF_NAME(Annots)));
			if (pdf_to_int(ctx, pdf_dict_get_inheritable(ctx, pg, PDF_NAME(Rotate))) % 360) rotated++;
			scan_resources(&sc, pdf_dict_get_inheritable(ctx, pg, PDF_NAME(Resources)), 0);
		}
		if (rotated) { snprintf(buf, sizeof buf, "%d page%s tourn\xc3\xa9""e%s dans le fichier", rotated, rotated > 1 ? "s" : "", rotated > 1 ? "s" : ""); xp_add(t, PL_KV, "Rotation", buf); }
		snprintf(buf, sizeof buf, "%d", annots);
		xp_add(t, PL_KV, "Annotations", buf);
		n = count_outline(&sc, pdf_dict_get(ctx, pdf_dict_get(ctx, root, PDF_NAME(Outlines)), PDF_NAME(First)), 0);
		snprintf(buf, sizeof buf, "%d", n);
		xp_add(t, PL_KV, "Signets", buf);
		n = count_fields(&sc, pdf_dict_get(ctx, pdf_dict_get(ctx, root, PDF_NAME(AcroForm)), PDF_NAME(Fields)), 0);
		fz_try(ctx) sig = pdf_count_signatures(ctx, pdf);
		fz_catch(ctx) sig = 0;
		if (n) { snprintf(buf, sizeof buf, "%d champ%s", n, n > 1 ? "s" : ""); xp_add(t, PL_KV, "Formulaire", buf); }
		if (sig) { snprintf(buf, sizeof buf, "%d", sig); xp_add(t, PL_KV, "Signatures", buf); }
		n = count_name_tree(&sc, pdf_dict_getp(ctx, root, "Names/EmbeddedFiles"), 0);
		snprintf(buf, sizeof buf, "%d", n);
		xp_add(t, PL_KV, "Pi\xc3\xa8""ces jointes", buf);
		snprintf(buf, sizeof buf, "%d%s", sc.images, sc.partial ? "  (analyse partielle)" : "");
		xp_add(t, PL_KV, "Images", buf);
		nlayers = 0;
		fz_try(ctx) nlayers = pdf_count_layers(ctx, pdf);
		fz_catch(ctx) nlayers = 0;
		snprintf(buf, sizeof buf, "%d", nlayers);
		xp_add(t, PL_KV, "Calques", buf);
		for (i = 0; i < nlayers && i < 200; i++) {
			const char *ln = NULL;
			fz_try(ctx) ln = pdf_layer_name(ctx, pdf, i);
			fz_catch(ctx) ln = NULL;
			xp_add(t, PL_KV, "", ln && *ln ? ln : "(sans nom)");
		}
		if (sc.nfonts == 0)
			snprintf(buf, sizeof buf, "aucune%s", sc.partial ? "  (analyse partielle)" : "  (textes vectoris\xc3\xa9s ou absents : rien \xc3\xa0 s\xc3\xa9lectionner)");
		else if (sc.missing)
			snprintf(buf, sizeof buf, "%d, dont %d non incorpor\xc3\xa9""e%s%s", sc.nfonts, sc.missing, sc.missing > 1 ? "s" : "", sc.partial ? "  (analyse partielle)" : "");
		else
			snprintf(buf, sizeof buf, "%d, toutes incorpor\xc3\xa9""es%s", sc.nfonts, sc.partial ? "  (analyse partielle)" : "");
		xp_add(t, PL_KV, "Polices", buf);
		for (i = 0; i < sc.nfonts && i < 300; i++) xp_add(t, PL_KV, "", sc.fonts[i]);
		if (sc.nfonts > 300) { snprintf(buf, sizeof buf, "\xe2\x80\xa6 et %d autres", sc.nfonts - 300); xp_add(t, PL_KV, "", buf); }
		/* sécurité */
		xp_add(t, PL_HEAD, "S\xc3\xa9""curit\xc3\xa9", NULL);
		if (!t->info[INFO_ENCRYPTION]) xp_add(t, PL_KV, "Protection", "aucune");
		else {
			static const struct { int p; const char *l; } perms[] = {
				{ FZ_PERMISSION_PRINT, "Impression" }, { FZ_PERMISSION_COPY, "Copie du texte" },
				{ FZ_PERMISSION_EDIT, "Modification" }, { FZ_PERMISSION_ANNOTATE, "Annotations" },
				{ FZ_PERMISSION_FORM, "Remplissage des formulaires" }, { FZ_PERMISSION_ASSEMBLE, "Assemblage des pages" },
			};
			xp_add(t, PL_KV, "Protection", t->info[INFO_ENCRYPTION]);
			xp_add(t, PL_KV, "Mot de passe \xc3\xa0 l'ouverture", t->password ? "oui" : "non");
			for (i = 0; i < (int)(sizeof perms / sizeof perms[0]); i++)
				xp_add(t, PL_KV, perms[i].l, fz_has_permission(ctx, d, perms[i].p) ? "autoris\xc3\xa9" : "interdit");
		}
	}
	fz_always(ctx) {
		for (i = 0; i < sc.nfonts; i++) free(sc.fonts[i]);
		free(sc.fonts);
		free(sc.seen);
		fz_drop_document(ctx, d);
	}
	fz_catch(ctx) {
		xp_add(t, PL_KV, "Analyse", "interrompue (fichier inhabituel)");
	}
}

/* lignes du panneau, refaites à chaque affichage (quelques dizaines, ou une par groupe de pages) */
static void props_build(void)
{
	static const char *labels[NINFO] = {
		"Format", "Protection", "Titre", "Auteur", "Sujet", "Mots-cl\xc3\xa9s",
		"Application", "Producteur PDF", "Cr\xc3\xa9\xc3\xa9 le", "Modifi\xc3\xa9 le",
	};
	char buf[700];
	const char *slash;
	int k, i, cur = current_page();
	nplines = 0;
	pl_add(PL_KV, "Fichier", T->name);
	slash = NULL;
	for (k = 0; T->path[k]; k++) if (T->path[k] == '/' || T->path[k] == '\\') slash = T->path + k;
	if (slash) { snprintf(buf, sizeof buf, "%.*s", (int)(slash - T->path), T->path); pl_add(PL_KV, "Dossier", buf); }
	if (T->file_size >= 0) {
		fmt_bytes(T->file_size, buf, sizeof buf);
		pl_add(PL_KV, "Taille", buf);
		fmt_file_time(T->file_mtime, buf, sizeof buf);
		if (buf[0]) pl_add(PL_KV, "Enregistr\xc3\xa9 le", buf);
	}
	snprintf(buf, sizeof buf, "%d", T->npages);
	pl_add(PL_KV, "Pages", buf);
	for (k = INFO_TITLE, i = 0; k < NINFO; k++) {
		if (!T->info[k]) continue;
		if (!i++) pl_add(PL_HEAD, "Document", NULL);
		if (k == INFO_CREATED || k == INFO_MODIFIED) fmt_pdf_date(T->info[k], buf, sizeof buf);
		else snprintf(buf, sizeof buf, "%s", T->info[k]);
		pl_add(PL_KV, labels[k], buf);
	}
	/* sections Technique et Sécurité (analysées à l'ouverture du panneau) */
	for (k = 0; k < T->nxprops; k++) {
		if (nplines == plines_cap) {
			plines_cap = plines_cap ? plines_cap * 2 : 64;
			plines = realloc(plines, plines_cap * sizeof *plines);
		}
		plines[nplines++] = T->xprops[k];
	}
	pl_add(PL_HEAD, "Dimensions des pages", NULL);
	for (i = 0; i < T->npages;) {
		int j = i + 1;
		fz_rect a = T->pages[i].bounds;
		char lab[64];
		while (j < T->npages) {
			fz_rect b = T->pages[j].bounds;
			if (fabsf((a.x1 - a.x0) - (b.x1 - b.x0)) > 0.5f || fabsf((a.y1 - a.y0) - (b.y1 - b.y0)) > 0.5f) break;
			j++;
		}
		if (j - i == 1) snprintf(lab, sizeof lab, "Page %d", i + 1);
		else if (i == 0 && j == T->npages) snprintf(lab, sizeof lab, "Toutes (%d)", T->npages);
		else snprintf(lab, sizeof lab, "Pages %d\xe2\x80\x93%d", i + 1, j);
		page_size_text(&T->pages[i], buf, sizeof buf);
		pl_add(cur >= i && cur < j && T->npages > 1 ? PL_SIZE_CUR : PL_SIZE, lab, buf);
		i = j;
	}
}

static void props_copy(void)
{
	size_t cap = 4096, len = 0;
	char *out = malloc(cap);
	int i;
	if (!out) return;
	props_build();
	out[0] = 0;
	for (i = 0; i < nplines; i++) {
		size_t need = strlen(plines[i].label) + strlen(plines[i].value) + 8;
		if (len + need >= cap) { cap = (cap + need) * 2; out = realloc(out, cap); }
		if (plines[i].kind == PL_HEAD) len += sprintf(out + len, "\r\n%s\r\n", plines[i].label);
		else {
			char *tab = strchr(plines[i].value, '\t');
			if (!plines[i].label[0]) len += sprintf(out + len, "    %s\r\n", plines[i].value);
			else if (tab) len += sprintf(out + len, "%s : %.*s  (%s)\r\n", plines[i].label, (int)(tab - plines[i].value), plines[i].value, tab + 1);
			else len += sprintf(out + len, "%s : %s\r\n", plines[i].label, plines[i].value);
		}
	}
	platform_set_clipboard(out);
	free(out);
	set_toast("Propri\xc3\xa9t\xc3\xa9s copi\xc3\xa9""es");
}

static void props_toggle(void)
{
	show_props = !show_props && has_doc();
	if (show_props) props_scan(T);
	props_tab = T;
	props_scroll = 0;
	show_help = 0;
	dirty = 1;
}

/* texte raccourci à maxw pixels : coupé à la fin, ou au milieu (chemins) */
static const char *fit_text(const char *s, int px, int bold, float maxw, int middle, char *buf, size_t n)
{
	size_t len = strlen(s), a, b;
	if (text_measure(s, px, bold) <= maxw) return s;
	if (!middle) {
		for (a = len; a > 0; a--) {
			if ((s[a] & 0xc0) == 0x80) continue;
			snprintf(buf, n, "%.*s\xe2\x80\xa6", (int)a, s);
			if (text_measure(buf, px, bold) <= maxw) return buf;
		}
		return "\xe2\x80\xa6";
	}
	for (a = len / 2, b = len / 2; a > 0 && b < len;) {
		do a--; while (a > 0 && (s[a] & 0xc0) == 0x80);
		do b++; while (b < len && (s[b] & 0xc0) == 0x80);
		snprintf(buf, n, "%.*s\xe2\x80\xa6%s", (int)a, s, s + b);
		if (text_measure(buf, px, bold) <= maxw) return buf;
	}
	return "\xe2\x80\xa6";
}

static void draw_props(void)
{
	int px = (int)(14 * ui), lh = (int)(px * 1.7f), pad = (int)(20 * ui), title = (int)(18 * ui);
	int i, w0 = 0, vis, first, nhead;
	float w1 = 0, wd = 0, wf = 0, maxv, x0, y0, w, h, y, top;
	char tbuf[800], hint[120];
	if (!has_doc() || props_tab != T) { show_props = 0; return; }
	props_build();
	for (i = 0; i < nplines; i++) {
		if (plines[i].kind == PL_HEAD) continue;
		int a = text_width(plines[i].label, px, 0);
		char *tab = strchr(plines[i].value, '\t');
		if (a > w0) w0 = a;
		if (tab) {   /* dimensions | format : deux colonnes */
			float d, f;
			*tab = 0;
			d = text_measure(plines[i].value, px, 1);
			f = text_measure(tab + 1, px, 1);
			*tab = '\t';
			if (d > wd) wd = d;
			if (f > wf) wf = f;
		} else {
			float b = text_measure(plines[i].value, px, 1);
			if (b > w1) w1 = b;
		}
	}
	if (wd + pad + wf > w1) w1 = wd + pad + wf;
	maxv = fmaxf(160 * ui, fminf(vw - 4 * pad - w0 - 40 * ui, 760 * ui));
	if (w1 > maxv) w1 = maxv;
	w = fmaxf(w0 + w1 + 3 * pad, 380 * ui);
	/* lignes visibles : le panneau tient dans la vue, le reste défile (molette, flèches) */
	nhead = 0;
	for (i = 0; i < nplines; i++) nhead += plines[i].kind == PL_HEAD;
	top = (float)(pad + title * 2);
	vis = (int)((vh - 16 * ui - top - pad - lh * 1.2f) / lh);
	if (vis < 3) vis = 3;
	if (vis > nplines + nhead) vis = nplines + nhead;
	props_scroll = clampd(props_scroll, 0, fmax(0, nplines + nhead - vis));
	first = (int)props_scroll;
	h = top + vis * lh + pad + lh * 1.2f;
	x0 = floorf((vw - w) / 2);
	y0 = fmaxf(8 * ui, floorf((vh - h) / 2));
	gfx_rect(0, 0, (float)vw, (float)vh, 0x60000000);
	gfx_rect(x0, y0, x0 + w, y0 + h, 0xff202226);
	gfx_rect(x0, y0, x0 + w, y0 + 2 * ui, 0xff4a90d9);
	draw_text("Propri\xc3\xa9t\xc3\xa9s du document", title, 1, x0 + pad, y0 + pad * 0.8f, 0xffffffff);
	/* une ligne vide avant chaque intertitre */
	{
		int slot = 0;
		y = y0 + top;
		for (i = 0; i < nplines && slot < first + vis; i++) {
			PropLine *l = &plines[i];
			if (l->kind == PL_HEAD) slot++;   /* ligne vide */
			if (slot >= first && slot < first + vis) {
				float ly = y + (slot - first) * lh;
				if (l->kind == PL_HEAD)
					draw_text(l->label, px, 1, x0 + pad, ly, 0xff8fb8e8);
				else {
					unsigned cv = l->kind == PL_SIZE_CUR ? 0xffffd27a : 0xffffffff;
					const char *v = fit_text(l->value, px, 1, w - w0 - 3 * pad, !strcmp(l->label, "Dossier"), tbuf, sizeof tbuf);
					if (l->kind == PL_SIZE_CUR)
						gfx_rect(x0 + pad / 2, ly - 3 * ui, x0 + w - pad / 2, ly + lh - 5 * ui, 0xff2e3138);
					draw_text(l->label, px, 0, x0 + pad, ly, 0xffc9ccd1);
					if (strchr(l->value, '\t')) {
						char *tab = strchr(l->value, '\t');
						snprintf(tbuf, sizeof tbuf, "%.*s", (int)(tab - l->value), l->value);
						draw_text(tbuf, px, 1, x0 + 2 * pad + w0, ly, cv);
						draw_text(tab + 1, px, 1, x0 + 2 * pad + w0 + wd + pad, ly, cv);
					} else if (!l->label[0])   /* élément d'une liste (police, calque) */
						draw_text(v, px, 0, x0 + 2 * pad + w0 + 10 * ui, ly, 0xffd6d9de);
					else
						draw_text(v, px, 1, x0 + 2 * pad + w0, ly, cv);
				}
			}
			slot++;
		}
	}
	if (nplines + nhead > vis) {   /* indicateur de défilement */
		float th = fmaxf(vis * lh * (float)vis / (nplines + nhead), 20 * ui);
		float t0 = y0 + top + (float)(props_scroll / (nplines + nhead - vis)) * (vis * lh - th);
		gfx_rect(x0 + w - 7 * ui, y0 + top, x0 + w - 4 * ui, y0 + top + vis * lh, 0xff33363c);
		gfx_rect(x0 + w - 7 * ui, t0, x0 + w - 4 * ui, t0 + th, 0xff9aa0a8);
	}
	snprintf(hint, sizeof hint, "Ctrl+C : copier    \xc2\xb7    \xc3\x89""chap : fermer%s",
			nplines + nhead > vis ? "    \xc2\xb7    molette : faire d\xc3\xa9""filer" : "");
	draw_text(hint, px - 1, 0, x0 + pad, y0 + h - pad * 0.5f - lh, 0xff8a9099);
}

/* trait épais quelconque (icônes vectorielles simples) */
static void line_quad(float x0, float y0, float x1, float y1, float w, unsigned argb)
{
	float dx = x1 - x0, dy = y1 - y0, l = sqrtf(dx * dx + dy * dy), nx, ny, xy[8];
	if (l <= 0) return;
	nx = -dy / l * w / 2; ny = dx / l * w / 2;
	xy[0] = x0 + nx; xy[1] = y0 + ny;
	xy[2] = x1 + nx; xy[3] = y1 + ny;
	xy[4] = x1 - nx; xy[5] = y1 - ny;
	xy[6] = x0 - nx; xy[7] = y0 - ny;
	gfx_quad(xy, argb);
}


/* ---------- historique des fichiers ouverts et page d'accueil ----------
   Fichier texte dans le dossier de données de Lire (%LOCALAPPDATA%\Lire sous Windows) :
   une ligne par fichier, du plus récent au plus ancien. Les miniatures (page 1) sont
   des PNG dans « miniatures », nommées d'après une empreinte du chemin. */

typedef struct {
	char *path;
	long long opened, size, mtime;
	int npages, tw, th;                /* tw, th : taille de la miniature (0 si aucune) */
	int missing;                       /* introuvable à la dernière tentative d'ouverture */
	/* affichage */
	unsigned ver, tex_ver;             /* version de la miniature sur disque / chargée */
	void *tex;
	int tex_failed, tex_w, tex_h, tex_box;   /* texture réduite au pixel près pour la carte */
	char *d_name, *d_dir;              /* nom et dossier raccourcis pour la carte */
	int d_key;
} Recent;

static Recent *recents;
static int nrecent;
static unsigned recent_ver_seq = 1;
static int home_hover = -1, home_hover_x, home_sel = -1, home_kbd;
static double home_scroll, home_hover_since;
static int home_textures;

enum { HH_NONE = 0, HH_OPEN = 1, HH_DROP = 2, HH_CARD = 1000, HH_REMOVE = 3000 };

static const char *base_dir_end(const char *p)
{
	const char *b = base_name(p);
	return b > p ? b - 1 : p;
}

static void history_file(char *buf, size_t n)
{
	const char *d = platform_data_dir();
	snprintf(buf, n, "%s/historique.txt", d ? d : ".");
}

static void thumb_file(const char *path, char *buf, size_t n)
{
	/* empreinte FNV-1a du chemin normalisé (casse et séparateurs) */
	uint64_t h = 1469598103934665603ull;
	const char *d = platform_data_dir(), *q;
	for (q = path; *q; q++) {
		int c = *q == '\\' ? '/' : tolower((unsigned char)*q);
		h = (h ^ (unsigned char)c) * 1099511628211ull;
	}
	snprintf(buf, n, "%s/miniatures/%016llx.png", d ? d : ".", (unsigned long long)h);
}

static void recent_free_display(Recent *r)
{
	if (r->tex) { gfx_tex_free(r->tex); r->tex = NULL; home_textures--; }
	r->tex_ver = 0;
	free(r->d_name); free(r->d_dir);
	r->d_name = r->d_dir = NULL;
	r->d_key = 0;
}

static void recent_free(Recent *r)
{
	recent_free_display(r);
	free(r->path);
	memset(r, 0, sizeof *r);
}

static void history_save(void)
{
	char file[1200];
	size_t cap = 64 + (size_t)nrecent * 1200, n = 0;
	char *buf;
	int i;
	if (!platform_data_dir()) return;
	buf = malloc(cap);
	if (!buf) return;
	n += snprintf(buf + n, cap - n, "Lire historique 1\n");
	for (i = 0; i < nrecent && n < cap; i++) {
		Recent *r = &recents[i];
		n += snprintf(buf + n, cap - n, "%lld\t%lld\t%lld\t%d\t%d\t%d\t%s\n",
				r->opened, r->size, r->mtime, r->npages, r->tw, r->th, r->path);
	}
	if (n > cap) n = cap;
	history_file(file, sizeof file);
	platform_write_file(file, buf, n);
	free(buf);
}

static void history_load(void)
{
	char file[1200], *data, *line, *next;
	size_t len = 0;
	history_file(file, sizeof file);
	data = platform_data_dir() ? platform_read_file(file, &len) : NULL;
	if (!data) return;
	recents = calloc(MAX_RECENT, sizeof *recents);
	for (line = data; line && *line && nrecent < MAX_RECENT; line = next) {
		long long o, sz, mt;
		int np, tw, th, used = 0, k;
		next = strchr(line, '\n');
		if (next) *next++ = 0;
		if (line[0] && line[strlen(line) - 1] == '\r') line[strlen(line) - 1] = 0;
		if (sscanf(line, "%lld\t%lld\t%lld\t%d\t%d\t%d\t%n", &o, &sz, &mt, &np, &tw, &th, &used) < 6 || used <= 0 || !line[used]) continue;
		for (k = 0; k < nrecent; k++) if (same_path(recents[k].path, line + used)) break;
		if (k < nrecent) continue;
		recents[nrecent].path = strdup(line + used);
		recents[nrecent].opened = o;
		recents[nrecent].size = sz;
		recents[nrecent].mtime = mt;
		recents[nrecent].npages = np;
		recents[nrecent].tw = tw > 0 && tw <= 4096 ? tw : 0;
		recents[nrecent].th = th > 0 && th <= 4096 ? th : 0;
		recents[nrecent].ver = recent_ver_seq++;
		nrecent++;
	}
	free(data);
}

static int history_find(const char *path)
{
	int i;
	for (i = 0; i < nrecent; i++)
		if (same_path(recents[i].path, path)) return i;
	return -1;
}

static void history_remove(int i, int del_thumb)
{
	char tf[1200];
	if (i < 0 || i >= nrecent) return;
	if (del_thumb) {
		thumb_file(recents[i].path, tf, sizeof tf);
		platform_remove_file(tf);
	}
	recent_free(&recents[i]);
	memmove(recents + i, recents + i + 1, (nrecent - i - 1) * sizeof *recents);
	nrecent--;
	memset(&recents[nrecent], 0, sizeof *recents);
	if (home_hover >= nrecent) home_hover = -1;
	if (home_sel >= nrecent) home_sel = nrecent - 1;
	dirty = 1;
}

/* Fichier ouvert avec succès : il passe en tête de l'historique ; sa miniature est
   (re)faite s'il n'en a pas ou s'il a changé depuis (nouvel export du plan). */
static void history_touch(Tab *t)
{
	char tf[1200];
	long long size = 0, mtime = 0, ts, tm;
	int i, have_thumb;
	Recent r;
	if (!t->path || !platform_data_dir()) return;
	if (!recents) recents = calloc(MAX_RECENT, sizeof *recents);
	platform_file_info(t->path, &size, &mtime);
	i = history_find(t->path);
	if (i >= 0) {
		r = recents[i];
		memmove(recents + 1, recents, i * sizeof *recents);
	} else {
		memset(&r, 0, sizeof r);
		r.path = strdup(t->path);
		if (nrecent == MAX_RECENT) history_remove(nrecent - 1, 1);
		memmove(recents + 1, recents, nrecent * sizeof *recents);
		nrecent++;
	}
	thumb_file(t->path, tf, sizeof tf);
	have_thumb = r.tw > 0 && r.size == size && r.mtime == mtime && platform_file_info(tf, &ts, &tm);
	r.opened = (long long)time(NULL);
	r.size = size;
	r.mtime = mtime;
	r.npages = t->npages;
	r.missing = 0;
	recents[0] = r;
	/* pas de miniature pour un document protégé par mot de passe */
	if (!have_thumb && !t->password) {
		mutex_lock(&mu);
		t->thumb_want = 1;
		cond_broadcast(&cv_load);
		mutex_unlock(&mu);
	}
	home_hover = home_sel = -1;
	history_save();
}

/* (thread principal) une miniature vient d'être rendue : on l'enregistre */
static void history_thumb_ready(const char *path, fz_buffer *png, int w, int h)
{
	char tf[1200];
	unsigned char *data;
	size_t len = fz_buffer_storage(ctx, png, &data);
	int i = history_find(path);
	if (i < 0) return;   /* retiré de la liste entre-temps */
	thumb_file(path, tf, sizeof tf);
	if (platform_write_file(tf, data, len)) {
		recents[i].tw = w;
		recents[i].th = h;
		recents[i].ver = recent_ver_seq++;
		recents[i].tex_failed = 0;
		history_save();
	}
}

/* charge la miniature d'une entrée en texture, réduite avec un vrai filtre à la taille
   exacte où elle est affichée (box_w x box_h) ; 0 si pas (encore) disponible */
static int recent_texture(Recent *r, int box_w, int box_h)
{
	char tf[1200];
	fz_image *img = NULL;
	fz_pixmap *pix = NULL, *sc = NULL;
	int box = box_w * 10000 + box_h;
	if (r->tex && r->tex_ver == r->ver && r->tex_box == box) return 1;
	if (r->tw <= 0 || r->tex_failed == (int)r->ver) return 0;
	if (r->tex) { gfx_tex_free(r->tex); r->tex = NULL; home_textures--; }
	thumb_file(r->path, tf, sizeof tf);
	fz_var(img);
	fz_var(pix);
	fz_var(sc);
	fz_try(ctx) {
		int w, h, n, x, y, fw, fh;
		ptrdiff_t st;
		const unsigned char *sp;
		double k;
		fz_pixmap *src;
		img = fz_new_image_from_file(ctx, tf);
		pix = fz_get_pixmap_from_image(ctx, img, NULL, NULL, NULL, NULL);
		w = fz_pixmap_width(ctx, pix); h = fz_pixmap_height(ctx, pix);
		r->tw = w; r->th = h;
		k = fmin(1.0, fmin((double)box_w / w, (double)box_h / h));
		fw = (int)floor(w * k + 0.5); fh = (int)floor(h * k + 0.5);
		if (fw < 1) fw = 1;
		if (fh < 1) fh = 1;
		src = pix;
		if (fw < w || fh < h) {
			sc = fz_scale_pixmap(ctx, pix, 0, 0, (float)fw, (float)fh, NULL);
			if (sc) src = sc;
		}
		w = fz_pixmap_width(ctx, src); h = fz_pixmap_height(ctx, src);
		n = fz_pixmap_components(ctx, src);
		st = fz_pixmap_stride(ctx, src);
		sp = fz_pixmap_samples(ctx, src);
		if (n == 1 && !fz_pixmap_alpha(ctx, src)) {
			unsigned char *g = malloc((size_t)w * h);
			for (y = 0; y < h; y++) memcpy(g + (size_t)y * w, sp + (size_t)y * st, w);
			r->tex = gfx_tex_create_gray(w, h, g);
			free(g);
		} else if (n >= 3) {
			unsigned char *b = malloc((size_t)w * h * 4);
			for (y = 0; y < h; y++)
				for (x = 0; x < w; x++) {
					const unsigned char *q = sp + (size_t)y * st + (size_t)x * n;
					unsigned char *d = b + ((size_t)y * w + x) * 4;
					d[0] = q[2]; d[1] = q[1]; d[2] = q[0]; d[3] = 255;
				}
			r->tex = gfx_tex_create(w, h, b, w * 4);
			free(b);
		}
		r->tex_w = w;
		r->tex_h = h;
		r->tex_box = box;
	}
	fz_always(ctx) {
		fz_drop_pixmap(ctx, sc);
		fz_drop_pixmap(ctx, pix);
		fz_drop_image(ctx, img);
	}
	fz_catch(ctx) {}
	if (!r->tex) { r->tex_failed = (int)r->ver; return 0; }
	r->tex_ver = r->ver;
	home_textures++;
	return 1;
}

/* textures de la page d'accueil libérées dès qu'un document est affiché */
static void home_free_textures(void)
{
	int i;
	for (i = 0; i < nrecent; i++)
		if (recents[i].tex) { gfx_tex_free(recents[i].tex); recents[i].tex = NULL; recents[i].tex_ver = 0; }
	home_textures = 0;
}

static void fmt_when(long long when, char *buf, size_t n)
{
	static const char *mois[] = { "janv.", "f\xc3\xa9vr.", "mars", "avr.", "mai", "juin", "juil.", "ao\xc3\xbbt", "sept.", "oct.", "nov.", "d\xc3\xa9""c." };
	static const char *jours[] = { "dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi" };
	time_t now = time(NULL), w = (time_t)when;
	struct tm a, b, *p;
	long days;
	p = localtime(&now); if (!p) { snprintf(buf, n, "-"); return; } a = *p;
	p = localtime(&w); if (!p) { snprintf(buf, n, "-"); return; } b = *p;
	{
		struct tm a0 = a, b0 = b;
		a0.tm_hour = b0.tm_hour = 12; a0.tm_min = b0.tm_min = a0.tm_sec = b0.tm_sec = 0;
		days = (long)lround(difftime(mktime(&a0), mktime(&b0)) / 86400.0);
	}
	if (days <= 0) snprintf(buf, n, "aujourd'hui %02d:%02d", b.tm_hour, b.tm_min);
	else if (days == 1) snprintf(buf, n, "hier %02d:%02d", b.tm_hour, b.tm_min);
	else if (days < 7) snprintf(buf, n, "%s %02d:%02d", jours[b.tm_wday], b.tm_hour, b.tm_min);
	else if (b.tm_year == a.tm_year) snprintf(buf, n, "%d %s", b.tm_mday, mois[b.tm_mon]);
	else snprintf(buf, n, "%d %s %d", b.tm_mday, mois[b.tm_mon], b.tm_year + 1900);
}

/* texte raccourci à une largeur donnée, avec « … » à la fin (ou au début : chemins) */
static char *ellipsize(const char *s, int px, int bold, float maxw, int from_start)
{
	size_t len = strlen(s), lo = 0, hi, best = 0;
	char *buf = malloc(len + 8);
	if (text_measure(s, px, bold) <= maxw) { memcpy(buf, s, len + 1); return buf; }
	hi = len;
	/* recherche dichotomique du plus long morceau qui tient (coupé sur un caractère entier) */
	while (lo <= hi) {
		size_t mid = (lo + hi) / 2, cut = mid;
		if (from_start) {
			while (cut < len && ((unsigned char)s[len - cut] & 0xc0) == 0x80) cut++;
			memcpy(buf, "\xe2\x80\xa6", 3);
			memcpy(buf + 3, s + len - cut, cut + 1);
		} else {
			while (cut > 0 && ((unsigned char)s[cut] & 0xc0) == 0x80) cut--;
			memcpy(buf, s, cut);
			memcpy(buf + cut, "\xe2\x80\xa6", 4);
		}
		if (text_measure(buf, px, bold) <= maxw) { best = cut; lo = mid + 1; }
		else { if (mid == 0) break; hi = mid - 1; }
	}
	if (from_start) {
		memcpy(buf, "\xe2\x80\xa6", 3);
		memcpy(buf + 3, s + len - best, best + 1);
	} else {
		memcpy(buf, s, best);
		memcpy(buf + best, "\xe2\x80\xa6", 4);
	}
	return buf;
}

typedef struct {
	float x0, cw, ch, gap, thumb_h, top, content_h, hx0, hw;
	float bx0, by0, bx1, by1;          /* bouton « Ouvrir un fichier » */
	int cols;
} HomeLayout;

static void home_layout(HomeLayout *L)
{
	float pad = 36 * ui, avail = vw - 2 * pad, bw;
	int rows;
	L->cw = 224 * ui;
	L->gap = 18 * ui;
	L->thumb_h = 158 * ui;
	L->ch = L->thumb_h + 68 * ui;
	L->cols = (int)floorf((avail + L->gap) / (L->cw + L->gap));
	if (L->cols < 1) L->cols = 1;
	L->hw = fmaxf(L->cols * (L->cw + L->gap) - L->gap, fminf(avail, 560 * ui));
	L->hx0 = floorf((vw - L->hw) / 2);
	L->x0 = L->hx0;
	bw = text_measure("Ouvrir un fichier\xe2\x80\xa6", (int)(14 * ui), 1) + 40 * ui;
	L->bx1 = L->hx0 + L->hw;
	L->bx0 = L->bx1 - bw;
	L->by0 = 34 * ui;
	L->by1 = L->by0 + 38 * ui;
	L->top = 150 * ui;
	rows = (nrecent + L->cols - 1) / L->cols;
	L->content_h = nrecent ? L->top + rows * (L->ch + L->gap) + 24 * ui : vh;
}

static void home_clamp_scroll(void)
{
	HomeLayout L;
	home_layout(&L);
	home_scroll = clampd(home_scroll, 0, fmax(0, L.content_h - vh));
}

static void card_pos(HomeLayout *L, int i, float *x, float *y)
{
	*x = L->x0 + (i % L->cols) * (L->cw + L->gap);
	*y = L->top + (i / L->cols) * (L->ch + L->gap) - (float)home_scroll;
}

static int home_hit(int x, int y)
{
	HomeLayout L;
	int i;
	home_layout(&L);
	if (x >= L.bx0 && x < L.bx1 && y >= L.by0 - home_scroll && y < L.by1 - home_scroll) return HH_OPEN;
	if (!nrecent) return y > L.top - 20 * ui ? HH_DROP : HH_NONE;
	for (i = 0; i < nrecent; i++) {
		float cx, cy;
		card_pos(&L, i, &cx, &cy);
		if (cy > vh || cy + L.ch < 0) continue;
		if (x >= cx && x < cx + L.cw && y >= cy && y < cy + L.ch) {
			float rx = cx + L.cw - 30 * ui, ry = cy + 4 * ui;
			if (x >= rx && x < rx + 26 * ui && y >= ry && y < ry + 26 * ui) return HH_REMOVE + i;
			return HH_CARD + i;
		}
	}
	return HH_NONE;
}

static void draw_home_card(HomeLayout *L, int i, int *loads)
{
	Recent *r = &recents[i];
	float x, y, bx0, by0, bw, bh, tx0, ty0, tx1, ty1;
	int hov = home_hover == HH_CARD + i || home_hover == HH_REMOVE + i, sel = home_kbd && home_sel == i;
	int pxn = (int)(13 * ui), pxs = (int)(11.5f * ui), key;
	char when[80], line3[160];
	card_pos(L, i, &x, &y);
	if (y > vh || y + L->ch < 0) return;
	gfx_rect(x, y, x + L->cw, y + L->ch, hov ? 0xff34383d : 0xff2b2e33);
	if (sel) {
		float b = 2 * ui;
		gfx_rect(x - b, y - b, x + L->cw + b, y, 0xff4a90d9);
		gfx_rect(x - b, y + L->ch, x + L->cw + b, y + L->ch + b, 0xff4a90d9);
		gfx_rect(x - b, y, x, y + L->ch, 0xff4a90d9);
		gfx_rect(x + L->cw, y, x + L->cw + b, y + L->ch, 0xff4a90d9);
	}
	/* zone de la miniature : la page, à ses proportions, avec une ombre */
	bx0 = x + 12 * ui; by0 = y + 12 * ui; bw = L->cw - 24 * ui; bh = L->thumb_h - 18 * ui;
	{
		float pw = r->tw > 0 ? (float)r->tw : 210, ph = r->th > 0 ? (float)r->th : 297;
		float k = fminf(bw / pw, bh / ph);
		tx0 = floorf(bx0 + (bw - pw * k) / 2); ty0 = floorf(by0 + (bh - ph * k) / 2);
		tx1 = tx0 + floorf(pw * k); ty1 = ty0 + floorf(ph * k);
	}
	gfx_rect(tx0 + 2 * ui, ty0 + 2 * ui, tx1 + 2 * ui, ty1 + 2 * ui, 0x60000000);
	{
		int bwp = (int)floorf(bw), bhp = (int)floorf(bh), box = bwp * 10000 + bhp;
		int fresh = r->tex && r->tex_ver == r->ver && r->tex_box == box;
		if (!fresh && r->tw > 0 && r->tex_failed != (int)r->ver) {
			if (*loads < 6) { (*loads)++; recent_texture(r, bwp, bhp); }
			else dirty = 1;   /* chargées quelques-unes par image */
		}
	}
	if (r->tex) {
		/* texture à la taille exacte de la vignette : dessinée au pixel près */
		tx0 = floorf(bx0 + (bw - r->tex_w) / 2); ty0 = floorf(by0 + (bh - r->tex_h) / 2);
		tx1 = tx0 + r->tex_w; ty1 = ty0 + r->tex_h;
		gfx_image(r->tex, 0, 0, (float)r->tex_w, (float)r->tex_h, tx0, ty0, tx1, ty1, 0);
	} else {
		/* pas encore de miniature : une page blanche stylisée */
		int pxp = (int)(12 * ui);
		gfx_rect(tx0, ty0, tx1, ty1, 0xffe9ebee);
		draw_text("PDF", pxp, 1, floorf((tx0 + tx1) / 2 - text_measure("PDF", pxp, 1) / 2), floorf((ty0 + ty1) / 2 - pxp * 0.7f), 0xff9aa0a8);
	}
	if (r->missing) gfx_rect(tx0, ty0, tx1, ty1, 0xb02b2e33);
	/* textes : nom, dossier, date et pages (raccourcis une fois pour toutes à cette largeur) */
	key = (int)(L->cw * 10 + ui * 100);
	if (r->d_key != key || !r->d_name) {
		char dir[1024];
		size_t dl = (size_t)(base_dir_end(r->path) - r->path);
		free(r->d_name); free(r->d_dir);
		if (dl >= sizeof dir) dl = sizeof dir - 1;
		memcpy(dir, r->path, dl);
		dir[dl] = 0;
		r->d_name = ellipsize(base_name(r->path), pxn, 1, L->cw - 24 * ui, 0);
		r->d_dir = ellipsize(dir[0] ? dir : "\xe2\x80\x94", pxs, 0, L->cw - 24 * ui, 1);
		r->d_key = key;
	}
	draw_text(r->d_name, pxn, 1, x + 12 * ui, y + L->thumb_h + 2 * ui, r->missing ? 0xff8a9099 : 0xffeceef1);
	draw_text(r->d_dir, pxs, 0, x + 12 * ui, y + L->thumb_h + 23 * ui, 0xff8a9099);
	if (r->missing) {
		draw_text("Introuvable (d\xc3\xa9plac\xc3\xa9 ou supprim\xc3\xa9 ?)", pxs, 0, x + 12 * ui, y + L->thumb_h + 41 * ui, 0xffe8a0a0);
	} else {
		fmt_when(r->opened, when, sizeof when);
		if (r->npages > 0) snprintf(line3, sizeof line3, "%s  \xc2\xb7  %d page%s", when, r->npages, r->npages > 1 ? "s" : "");
		else snprintf(line3, sizeof line3, "%s", when);
		draw_text(line3, pxs, 0, x + 12 * ui, y + L->thumb_h + 41 * ui, 0xff8a9099);
	}
	/* bouton « retirer de la liste » au survol */
	if (hov) {
		float rx = x + L->cw - 30 * ui, ry = y + 4 * ui, c = 13 * ui, sz = 4.5f * ui;
		int on = home_hover == HH_REMOVE + i;
		gfx_rect(rx, ry, rx + 26 * ui, ry + 26 * ui, on ? 0xffc0453a : 0xd0202226);
		line_quad(rx + c - sz, ry + c - sz, rx + c + sz, ry + c + sz, 1.6f * ui, 0xffffffff);
		line_quad(rx + c - sz, ry + c + sz, rx + c + sz, ry + c - sz, 1.6f * ui, 0xffffffff);
	}
}

static void draw_home(void)
{
	HomeLayout L;
	int i, loads = 0, big = (int)(26 * ui), px = (int)(14 * ui), pxs = (int)(13 * ui);
	float sy;
	home_clamp_scroll();
	home_layout(&L);
	sy = -(float)home_scroll;
	draw_text("Lire", big, 1, L.hx0, L.by0 + sy + 2 * ui, 0xffffffff);
	draw_text("Glissez des PDF dans la fen\xc3\xaatre, ou ouvrez-en un  \xc2\xb7  F1 : aide", pxs, 0, L.hx0, L.by0 + sy + 48 * ui, 0xff9aa0a8);
	/* bouton Ouvrir */
	{
		int on = home_hover == HH_OPEN;
		float tw = text_measure("Ouvrir un fichier\xe2\x80\xa6", px, 1);
		gfx_rect(L.bx0, L.by0 + sy, L.bx1, L.by1 + sy, on ? 0xff5a9de3 : 0xff4a90d9);
		draw_text("Ouvrir un fichier\xe2\x80\xa6", px, 1, floorf((L.bx0 + L.bx1 - tw) / 2), floorf(L.by0 + sy + (L.by1 - L.by0) / 2 - px * 0.72f), 0xffffffff);
	}
	if (!nrecent) {
		/* aucun historique : grande zone de dépôt */
		float z0 = L.top - 20 * ui, z1 = fmaxf(z0 + 160 * ui, vh - 40 * ui), b = 1.5f * ui, d;
		const char *l1 = "Glissez un ou plusieurs fichiers PDF ici";
		const char *l2 = "Les fichiers ouverts appara\xc3\xaetront ici, avec un aper\xc3\xa7u de leur premi\xc3\xa8re page.";
		unsigned col = home_hover == HH_DROP ? 0xff6c727a : 0xff52575e;
		for (d = L.hx0; d < L.hx0 + L.hw; d += 14 * ui) {
			gfx_rect(d, z0, fminf(d + 8 * ui, L.hx0 + L.hw), z0 + b, col);
			gfx_rect(d, z1 - b, fminf(d + 8 * ui, L.hx0 + L.hw), z1, col);
		}
		for (d = z0; d < z1; d += 14 * ui) {
			gfx_rect(L.hx0, d, L.hx0 + b, fminf(d + 8 * ui, z1), col);
			gfx_rect(L.hx0 + L.hw - b, d, L.hx0 + L.hw, fminf(d + 8 * ui, z1), col);
		}
		draw_text(l1, (int)(19 * ui), 1, floorf(L.hx0 + (L.hw - text_measure(l1, (int)(19 * ui), 1)) / 2), floorf((z0 + z1) / 2 - 30 * ui), 0xffe6e8eb);
		draw_text(l2, pxs, 0, floorf(L.hx0 + (L.hw - text_measure(l2, pxs, 0)) / 2), floorf((z0 + z1) / 2 + 6 * ui), 0xff9aa0a8);
		return;
	}
	draw_text("R\xc3\xa9""cemment ouverts", px, 1, L.hx0, L.top - 34 * ui + sy, 0xffc9ccd1);
	for (i = 0; i < nrecent; i++) draw_home_card(&L, i, &loads);
	/* barre de défilement (indication) */
	if (L.content_h > vh) {
		float h = fmaxf(vh * vh / L.content_h, 30 * ui), t0 = (float)(home_scroll / (L.content_h - vh)) * (vh - h);
		gfx_rect(vw - 6 * ui, t0, vw - 2 * ui, t0 + h, 0x80a0a6ae);
	}
	/* chemin complet en infobulle */
	if (home_hover >= HH_CARD && home_hover < HH_REMOVE && !home_kbd && platform_time() - home_hover_since > 0.6) {
		Recent *r = &recents[home_hover - HH_CARD];
		int pt = (int)lround(12 * ui);
		float cx, cy, pad = 7 * ui, w, h, tx;
		TextTex *tt = text_get(r->path, pt, 0);
		card_pos(&L, home_hover - HH_CARD, &cx, &cy);
		w = tt->w + 2 * pad; h = tt->h + pad;
		tx = fminf(fmaxf(4, (float)home_hover_x - w / 2), vw - 4 - w);
		cy = cy + L.ch + 4 * ui;
		if (cy + h > vh - 4) cy = cy - L.ch - h - 8 * ui;
		gfx_rect(tx, cy, tx + w, cy + h, 0xf0101113);
		draw_text(r->path, pt, 0, tx + pad, cy + pad / 2, 0xffe6e8eb);
	}
}

/* rend visible la carte i (clavier) */
static void home_reveal(int i)
{
	HomeLayout L;
	float x, y;
	home_layout(&L);
	card_pos(&L, i, &x, &y);
	if (y < 0) home_scroll += y - 12 * ui;
	else if (y + L.ch > vh) home_scroll += y + L.ch - vh + 12 * ui;
	home_clamp_scroll();
}

static void home_open(int i)
{
	long long sz, mt;
	char *path, msg[600];
	if (i < 0 || i >= nrecent) return;
	path = strdup(recents[i].path);
	if (!platform_file_info(path, &sz, &mt)) {
		recents[i].missing = 1;
		snprintf(msg, sizeof msg, "Introuvable : \xc2\xab %s \xc2\xbb (d\xc3\xa9plac\xc3\xa9, renomm\xc3\xa9 ou supprim\xc3\xa9 ?)", base_name(path));
		set_toast(msg);
		free(path);
		dirty = 1;
		return;
	}
	recents[i].missing = 0;
	core_open(path);
	free(path);
}

static void home_clear_all(void)
{
	while (nrecent > 0) history_remove(nrecent - 1, 1);
	home_scroll = 0;
	history_save();
}

static void home_context_menu(int i, int x, int y)
{
	const char *labels[] = { "Ouvrir", "Afficher dans le dossier", "Copier le chemin", "", "Retirer de la liste", "Effacer tout l'historique\xe2\x80\xa6" };
	int flags[] = { 0, 0, 0, MENU_SEPARATOR, 0, 0 };
	int r = platform_context_menu(labels, flags, 6, x, y + bar_h);
	char *path;
	if (i < 0 || i >= nrecent) return;
	path = strdup(recents[i].path);
	switch (r) {
	case 0: home_open(i); break;
	case 1: platform_show_in_folder(path); break;
	case 2: platform_set_clipboard(path); set_toast("Chemin copi\xc3\xa9"); break;
	case 4: history_remove(i, 1); history_save(); break;
	case 5: {
		char q[120];
		const char *l2[] = { q, "", "Effacer l'historique", "Annuler" };
		int f2[] = { MENU_DISABLED, MENU_SEPARATOR, 0, 0 };
		snprintf(q, sizeof q, "Effacer les %d fichiers r\xc3\xa9""cents ?", nrecent);
		if (platform_context_menu(l2, f2, 4, x, y + bar_h) == 2) home_clear_all();
		break;
	}
	}
	free(path);
	dirty = 1;
}

static void home_mouse_down(int btn, int x, int y)
{
	int h = home_hit(x, y);
	home_kbd = 0;
	if (btn == BTN_LEFT) {
		if (h == HH_OPEN || h == HH_DROP) platform_open_dialog();
		else if (h >= HH_REMOVE) { history_remove(h - HH_REMOVE, 1); history_save(); home_clamp_scroll(); }
		else if (h >= HH_CARD) home_open(h - HH_CARD);
	} else if (btn == BTN_RIGHT && h >= HH_CARD) {
		int i = h >= HH_REMOVE ? h - HH_REMOVE : h - HH_CARD;
		home_context_menu(i, x, y);
	} else if (btn == BTN_MIDDLE && h >= HH_CARD && h < HH_REMOVE) {
		home_open(h - HH_CARD);
	}
	home_hover = home_hit(x, y);
}

static void home_mouse_move(int x, int y)
{
	int h = y >= 0 ? home_hit(x, y) : HH_NONE;
	if (h != home_hover) {
		home_hover = h;
		home_hover_since = platform_time();
		dirty = 1;
	} else if (h >= HH_CARD && abs(x - home_hover_x) > 40) {
		dirty = 1;
	}
	home_hover_x = x;
	if (home_kbd) { home_kbd = 0; dirty = 1; }
}

static void home_key(int key)
{
	HomeLayout L;
	int cols;
	if (!nrecent) {
		if (key == K_ENTER) platform_open_dialog();
		return;
	}
	home_layout(&L);
	cols = L.cols;
	if (!home_kbd || home_sel < 0) {
		if (key == K_LEFT || key == K_RIGHT || key == K_UP || key == K_DOWN || key == K_HOME || key == K_END || key == K_ENTER) {
			home_kbd = 1;
			if (home_sel < 0) home_sel = 0;
			if (key != K_ENTER) { home_reveal(home_sel); dirty = 1; return; }
		}
	}
	switch (key) {
	case K_LEFT: home_sel = home_sel > 0 ? home_sel - 1 : 0; break;
	case K_RIGHT: home_sel = home_sel + 1 < nrecent ? home_sel + 1 : home_sel; break;
	case K_UP: if (home_sel - cols >= 0) home_sel -= cols; break;
	case K_DOWN: home_sel = home_sel + cols < nrecent ? home_sel + cols : nrecent - 1; break;
	case K_HOME: home_sel = 0; break;
	case K_END: home_sel = nrecent - 1; break;
	case K_PGDN: home_scroll += vh * 0.9; home_clamp_scroll(); dirty = 1; return;
	case K_PGUP: home_scroll -= vh * 0.9; home_clamp_scroll(); dirty = 1; return;
	case K_ENTER: if (home_kbd && home_sel >= 0) home_open(home_sel); return;
	case K_DELETE:
		if (home_kbd && home_sel >= 0) {
			history_remove(home_sel, 1);
			history_save();
			if (home_sel >= nrecent) home_sel = nrecent - 1;
			home_clamp_scroll();
		}
		return;
	default: return;
	}
	home_kbd = 1;
	home_reveal(home_sel);
	dirty = 1;
}

/* accès pour les tests */
int core_home_count(void) { return nrecent; }

int core_home_card_center(int i, int *x, int *y)
{
	HomeLayout L;
	float cx, cy;
	if (!on_home() || i < 0 || i >= nrecent) return 0;
	home_layout(&L);
	card_pos(&L, i, &cx, &cy);
	*x = (int)(cx + L.cw / 2);
	*y = (int)(cy + L.thumb_h / 2) + bar_h;
	return cy + L.ch > 0 && cy < vh;
}

int core_home_thumb(int i, int *w, int *h)
{
	if (i < 0 || i >= nrecent) return 0;
	*w = recents[i].tw;
	*h = recents[i].th;
	return recents[i].tw > 0;
}

const char *core_home_path(int i) { return i >= 0 && i < nrecent ? recents[i].path : NULL; }

/* Barres de défilement : piste opaque (lisible sur un plan blanc comme sur le fond sombre),
   curseur clair qui s'éclaircit au survol et pendant le glissement, repères de début de page
   sur la piste verticale, et bulle « Page n / N » au survol ou pendant le glissement. */
#define SBC_TRACK       0xff2b2d31
#define SBC_EDGE        0xff1a1b1e
#define SBC_TICK        0xff5a5f67
#define SBC_THUMB       0xff9aa0a8
#define SBC_THUMB_HOVER 0xffc4c9d0
#define SBC_THUMB_DRAG  0xffe8ebef

static void page_bubble(const char *s, float right, float cy)
{
	int px = (int)(15 * ui), pad = (int)(9 * ui);
	TextTex *tt = text_get(s, px, 1);
	float h = tt->h + pad, y0 = cy - h / 2, x1 = right - 8 * ui, x0 = x1 - tt->w - 2 * pad;
	if (y0 < 4 * ui) y0 = 4 * ui;
	if (y0 + h > vh - 4 * ui) y0 = vh - 4 * ui - h;
	gfx_rect(x0, y0, x1, y0 + h, 0xf0202226);
	gfx_rect(x1 - 3 * ui, y0, x1, y0 + h, 0xff4a90d9);
	draw_text(s, px, 1, x0 + pad, y0 + pad / 2.0f, 0xffffffff);
}

/* libellé de la rangée r : « 12 » ou « 12–13 » en deux pages */
static void row_label(int r, char *buf, size_t n)
{
	Row *row = &T->rows[r];
	if (row->n == 2) snprintf(buf, n, "%d\xe2\x80\x93%d", row->first + 1, row->first + 2);
	else snprintf(buf, n, "%d", row->first + 1);
}

static void draw_vbar(float a, float b, float c, float d, float t0, float t1)
{
	char buf[80], pg[32];
	float len = d - b;
	gfx_rect(a, b, c, d, SBC_TRACK);
	gfx_rect(a, b, a + 1, d, SBC_EDGE);
	/* repères de début de page (défilement continu), s'ils restent espacés */
	if (T->continuous && T->nrows > 1 && len * T->rows[1].top / T->ch >= 5 * ui) {
		int r;
		float last = -1e9f;
		for (r = 1; r < T->nrows; r++) {
			float y = b + (float)(T->rows[r].top - gap / 2.0) / (float)T->ch * len;
			if (y - last < 4 * ui) continue;
			gfx_rect(a + 4 * ui, floorf(y), c - 4 * ui, floorf(y) + fmaxf(1, floorf(ui)), SBC_TICK);
			last = y;
		}
	}
	gfx_rect(a + 3 * ui, t0 + 2 * ui, c - 3 * ui, t1 - 2 * ui,
			drag == DRAG_VBAR ? SBC_THUMB_DRAG : sb_hover == SBH_VTHUMB ? SBC_THUMB_HOVER : SBC_THUMB);
	if (T->npages <= 1) return;
	if (drag == DRAG_VBAR) {
		row_label(T->pages[current_page()].row, pg, sizeof pg);
		snprintf(buf, sizeof buf, "Page %s / %d", pg, T->npages);
		page_bubble(buf, a, (t0 + t1) / 2);
	} else if (drag == DRAG_NONE && sb_hover == SBH_VTRACK && T->continuous) {
		/* page sur laquelle un glissement du curseur jusqu'ici amènerait */
		double f = clampd((sb_hover_y - b - (t1 - t0) / 2) / fmax(len - (t1 - t0), 1), 0, 1);
		double sy = f * (T->ch - vh);
		row_label(row_at_y(sy + vh / 2.0), pg, sizeof pg);
		snprintf(buf, sizeof buf, "Page %s / %d", pg, T->npages);
		page_bubble(buf, a, (float)sb_hover_y);
	}
}

static void draw_overlays(void)
{
	char buf[300];
	float a, b, c, d, t0, t1;
	int px = (int)(13 * ui);
	double t = platform_time();

	if (on_home()) draw_home();

	if (drag == DRAG_AUTO) {
		int s = (int)lround(30 * ui);
		if (s != icon_auto_size || !icon_auto) {
			if (icon_auto) gfx_tex_free(icon_auto);
			icon_auto = make_auto_icon(s);
			icon_auto_size = s;
		}
		if (icon_auto)
			gfx_image(icon_auto, 0, 0, (float)s, (float)s, mx0 - s / 2.0f, my0 - s / 2.0f, mx0 + s / 2.0f, my0 + s / 2.0f, 0xffffffff);
	}

	if (drag == DRAG_ZOOM) {
		float x0 = (float)(mx0 < mx ? mx0 : mx), x1 = (float)(mx0 < mx ? mx : mx0);
		float y0 = (float)(my0 < my ? my0 : my), y1 = (float)(my0 < my ? my : my0);
		gfx_rect(x0, y0, x1, y1, 0x304a90d9);
		gfx_rect(x0, y0, x1, y0 + 1, 0xff4a90d9);
		gfx_rect(x0, y1 - 1, x1, y1, 0xff4a90d9);
		gfx_rect(x0, y0, x0 + 1, y1, 0xff4a90d9);
		gfx_rect(x1 - 1, y0, x1, y1, 0xff4a90d9);
	}

	if (vbar(&a, &b, &c, &d, &t0, &t1)) draw_vbar(a, b, c, d, t0, t1);
	if (hbar(&a, &b, &c, &d, &t0, &t1)) {
		gfx_rect(a, b, c, d, SBC_TRACK);
		gfx_rect(a, b, c, b + 1, SBC_EDGE);
		gfx_rect(t0 + 2 * ui, b + 3 * ui, t1 - 2 * ui, d - 3 * ui,
				drag == DRAG_HBAR ? SBC_THUMB_DRAG : sb_hover == SBH_HTHUMB ? SBC_THUMB_HOVER : SBC_THUMB);
	}
	if (vbar(&a, &b, &c, &d, &t0, &t1) && hbar(&a, &b, &c, &d, &t0, &t1))
		gfx_rect((float)(vw - sbw), (float)(vh - sbw), (float)vw, (float)vh, SBC_TRACK);   /* coin */

	if (has_doc()) {
		int w, pad = (int)(8 * ui), right = vw - (T->ch > vh ? sbw : 0) - (int)(10 * ui);
		int bottom = vh - (T->cw > vw ? sbw : 0) - (int)(10 * ui);
		TextTex *st;
		{
			char pg[48];
			int cp = current_page();
			Row *row = &T->rows[T->pages[cp].row];
			if (row->n == 2 && T->cw <= vw) snprintf(pg, sizeof pg, "%d\xe2\x80\x93%d", row->first + 1, row->first + 2);
			else snprintf(pg, sizeof pg, "%d", cp + 1);
			if (T->rot)
				snprintf(buf, sizeof buf, "%s / %d    %.0f %%    %d\xc2\xb0%s", pg, T->npages, core_zoom_percent(),
						T->rot, core_view_complete() ? "" : "   \xe2\x80\xa6");
			else
				snprintf(buf, sizeof buf, "%s / %d    %.0f %%%s", pg, T->npages, core_zoom_percent(),
						core_view_complete() ? "" : "   \xe2\x80\xa6");
		}
		st = text_get(buf, px, 0);
		w = st->w;
		gfx_rect((float)(right - w - 2 * pad), (float)(bottom - st->h - pad), (float)right, (float)bottom, 0xc0202226);
		draw_text(buf, px, 0, (float)(right - w - pad), (float)(bottom - st->h - pad / 2), 0xffe6e8eb);
	}

	/* adresse du lien survolé, en bas à gauche (comme un navigateur) */
	if (drag == DRAG_NONE && hover == HIT_NONE && !show_help && !show_props) {
		PLink *l = get_link(link_tab, link_pg, link_ix);
		if (l) {
			char lb[400];
			int px = (int)(12 * ui), pad = (int)(7 * ui);
			float bottom = (float)(vh - (T->cw > vw ? sbw : 0)) - 10 * ui;
			TextTex *lt;
			if (l->page >= 0) snprintf(lb, sizeof lb, "Aller \xc3\xa0 la page %d", l->page + 1);
			else snprintf(lb, sizeof lb, "%.120s%s", l->uri, strlen(l->uri) > 120 ? "\xe2\x80\xa6" : "");
			lt = text_get(lb, px, 0);
			gfx_rect(10 * ui, bottom - lt->h - pad, 10 * ui + lt->w + 2 * pad, bottom, 0xe0202226);
			draw_text(lb, px, 0, 10 * ui + pad, bottom - lt->h - pad / 2.0f, 0xffe6e8eb);
		}
	}

	if (show_props) draw_props();

	if (toast[0] && t < toast_until) {
		int big = (int)(15 * ui), pad = (int)(11 * ui);
		TextTex *tt = text_get(toast, big, 1);
		int w = tt->w, th = tt->h;
		float x0 = floorf((vw - w) / 2.0f) - pad, y0 = floorf(vh * 0.82f);
		gfx_rect(x0, y0, x0 + w + 2 * pad, y0 + th + 2 * pad, 0xe0202226);
		draw_text(toast, big, 1, x0 + pad, y0 + pad, 0xffffffff);
	}

	if (input_mode == INPUT_FIND && has_doc()) {
		/* barre de recherche en haut à droite : libellé, champ, compteur, ‹préc.› ‹suiv.› ‹fermer› */
		int px = (int)(14 * ui), total, rank, pending, k;
		float pad = 8 * ui, fw = 230 * ui, wc, h, x0, y0 = 8 * ui, x1, fx0, fx1, tx, ty;
		char cnt[96];
		find_counts(&total, &rank, &pending);
		if (!find_q[0]) cnt[0] = 0;
		else if (pending && total == 0) snprintf(cnt, sizeof cnt, "recherche\xe2\x80\xa6");
		else if (total == 0) snprintf(cnt, sizeof cnt, "aucun r\xc3\xa9sultat");
		else if (find_page >= 0 && rank > 0) snprintf(cnt, sizeof cnt, "%d / %d%s", rank, total, pending ? "+" : "");
		else snprintf(cnt, sizeof cnt, "%d r\xc3\xa9sultat%s%s", total, total > 1 ? "s" : "", pending ? "+" : "");
		h = text_get("Rechercher", px, 0)->h + 2 * pad;
		fbar_btn = h;
		wc = fmaxf(text_measure("8888 / 88888", px - 1, 0), cnt[0] ? text_measure(cnt, px - 1, 0) : 0);
		x1 = vw - (T->ch > vh ? sbw : 0) - 12 * ui;
		x0 = x1 - (text_measure("Rechercher", px, 1) + fw + wc + 3 * h + 5 * pad);
		if (x0 < 8 * ui) { fw -= 8 * ui - x0; x0 = 8 * ui; if (fw < 60 * ui) fw = 60 * ui; }
		fbar_x0 = x0; fbar_y0 = y0; fbar_x1 = x1; fbar_y1 = y0 + h;
		gfx_rect(x0, y0, x1, y0 + h, 0xf4202226);
		gfx_rect(x0, y0, x1, y0 + 2 * ui, 0xff4a90d9);
		ty = y0 + pad;
		tx = x0 + pad;
		tx += draw_text("Rechercher", px, 1, tx, ty, 0xff9aa0a8) + pad;
		/* champ de saisie */
		fx0 = tx; fx1 = tx + fw;
		fbar_fx0 = fx0; fbar_fx1 = fx1;
		gfx_rect(fx0, y0 + 5 * ui, fx1, y0 + h - 5 * ui, 0xff3a3d42);
		gfx_rect(fx0 + 1, y0 + 5 * ui + 1, fx1 - 1, y0 + h - 5 * ui - 1, 0xff141518);
		find_px = px;
		if (find_q[0]) {
			/* texte plus long que le champ : on en montre la partie autour du curseur */
			float gx[sizeof find_q], avail = fw - 14 * ui, ox = fx0 + 5 * ui + 1;   /* draw_text décale d'1 px */
			int n = (int)strlen(find_q), e, sa, sb;
			char vis[sizeof find_q];
			if (find_cur > n) find_cur = n;
			if (find_anchor > n) find_anchor = n;
			find_layout(px, gx);
			if (find_view > find_cur) find_view = find_cur;
			while (find_view < find_cur && gx[find_cur] - gx[find_view] > avail) find_view = utf8_next(find_q, find_view);
			while (find_view > 0 && gx[n] - gx[utf8_prev(find_q, find_view)] <= avail) find_view = utf8_prev(find_q, find_view);
			find_tx = ox - gx[find_view];
			for (e = find_view; find_q[e] && gx[utf8_next(find_q, e)] - gx[find_view] <= avail; e = utf8_next(find_q, e)) {}
			/* sélection (surlignée), texte, curseur */
			sa = find_cur < find_anchor ? find_cur : find_anchor;
			sb = find_cur < find_anchor ? find_anchor : find_cur;
			if (sa < find_view) sa = find_view;
			if (sb > e) sb = e;
			if (sa < sb) gfx_rect(find_tx + gx[sa], y0 + 7 * ui, find_tx + gx[sb], y0 + h - 7 * ui, 0xff3d6fb0);
			memcpy(vis, find_q + find_view, e - find_view);
			vis[e - find_view] = 0;
			if (vis[0]) draw_text(vis, px, 0, fx0 + 5 * ui, ty, 0xffffffff);
			if (find_cur == find_anchor) {
				float cx = find_tx + gx[find_cur] - 0.5f * ui;
				gfx_rect(cx, y0 + 9 * ui, cx + 1.2f * ui, y0 + h - 9 * ui, 0xffffffff);
			}
		} else {
			find_view = find_cur = find_anchor = 0;
			find_tx = fx0 + 5 * ui + 1;
			gfx_rect(fx0 + 6 * ui, y0 + 9 * ui, fx0 + 6 * ui + 1.2f * ui, y0 + h - 9 * ui, 0xffffffff);
			draw_text("Entr\xc3\xa9""e : suivant", px - 1, 0, fx0 + 12 * ui, ty + 1, 0xff6c7178);
		}
		tx = fx1 + pad;
		if (cnt[0])
			draw_text(cnt, px - 1, 0, tx, ty + 1, total == 0 && !pending ? 0xffe8a0a0 : 0xffb8bec6);
		/* boutons */
		for (k = 0; k < 3; k++) {
			float bx = x1 - (3 - k) * h, cx = bx + h / 2, cy = y0 + h / 2 + 1 * ui, sz = 4.5f * ui, lw = 1.6f * ui;
			unsigned col = (k < 2 && total == 0) ? 0xff5c6168 : 0xffd0d4da;
			fbtn_x[k] = bx;
			if (find_hover == k + 1) gfx_rect(bx + 2 * ui, y0 + 4 * ui, bx + h - 2 * ui, y0 + h - 2 * ui, 0xff3a3d42);
			if (k == 0) {          /* précédent : chevron vers le haut */
				line_quad(cx - sz, cy + sz / 2, cx, cy - sz / 2, lw, col);
				line_quad(cx, cy - sz / 2, cx + sz, cy + sz / 2, lw, col);
			} else if (k == 1) {   /* suivant : chevron vers le bas */
				line_quad(cx - sz, cy - sz / 2, cx, cy + sz / 2, lw, col);
				line_quad(cx, cy + sz / 2, cx + sz, cy - sz / 2, lw, col);
			} else {               /* fermer */
				line_quad(cx - sz, cy - sz, cx + sz, cy + sz, lw, col);
				line_quad(cx - sz, cy + sz, cx + sz, cy - sz, lw, col);
			}
		}
	} else if (input_mode != INPUT_NONE) {
		int big = (int)(17 * ui), pad = (int)(16 * ui), w;
		float x0, y0, bw = 360 * ui;
		if (input_mode == INPUT_GOTO) {
			snprintf(buf, sizeof buf, "Aller \xc3\xa0 la page (1 \xe2\x80\x93 %d) :  %s_", T ? T->npages : 0, input_buf);
		} else {
			char stars[200];
			int k, n = 0;
			for (k = 0; input_buf[k] && n < 60; k++)
				if ((input_buf[k] & 0xc0) != 0x80) stars[n++] = '*';
			stars[n] = 0;
			snprintf(buf, sizeof buf, "Mot de passe :  %s_", stars);
		}
		w = text_width(buf, big, 1);
		if (w + 2 * pad > bw) bw = (float)(w + 2 * pad);
		x0 = floorf((vw - bw) / 2);
		y0 = floorf(vh * 0.25f);
		gfx_rect(x0, y0, x0 + bw, y0 + text_get(buf, big, 1)->h + 2 * pad, 0xf0202226);
		gfx_rect(x0, y0, x0 + bw, y0 + 2 * ui, 0xff4a90d9);
		draw_text(buf, big, 1, x0 + pad, y0 + pad, 0xffffffff);
	}

	if (show_help) draw_help();
}

/* Défilement automatique (clic molette maintenu) : la vue file dans la direction du
   curseur par rapport au point de départ, d'autant plus vite qu'il en est loin. */
static double auto_last;

static int auto_active(void)
{
	return drag == DRAG_AUTO && has_doc() && hypot(mx - mx0, my - my0) > 8 * ui;
}

static void autoscroll_step(void)
{
	double t = platform_time(), dt = t - auto_last, dx = mx - mx0, dy = my - my0, d = hypot(dx, dy), e, v;
	auto_last = t;
	if (!auto_active()) return;
	if (dt > 0.05) dt = 0.05;            /* après une pause : pas de saut */
	e = (d - 8 * ui) / ui;                /* distance utile, en pixels « 96 dpi » */
	v = (7.0 * e + 0.02 * e * e) * ui;    /* pixels par seconde : 50 px -> ~400 px/s, 200 px -> ~2200 px/s */
	T->sx += v * dx / d * dt;
	T->sy += v * dy / d * dt;
	clamp_scroll();
	view_dirty = 1;
}

/* Garde prêtes, en textures, les tuiles déjà calculées dont on aura besoin au prochain
   geste : la couronne autour de l'écran, et la zone visible aux crans de zoom voisins.
   Un cran de molette ou un déplacement s'affichent ainsi sans rien envoyer. */
static void warm_textures(void)
{
	Tab *t = T;
	int first, last, i, pass, R = render_level(t, t->level), lv[3];
	double mx[3], my[3];
	lv[0] = R; mx[0] = TILE; my[0] = TILE;
	lv[1] = grid_floor(t->level) + GRID; mx[1] = my[1] = 0;
	lv[2] = grid_ceil(t->level) - GRID; mx[2] = vw * 0.15; my[2] = vh * 0.15;
	if (lv[1] > t->max_level) lv[1] = R;
	if (lv[2] < t->min_level) lv[2] = R;
	visible_range(&first, &last);
	for (pass = 0; pass < 3; pass++) {
		if (pass > 0 && lv[pass] == R) continue;
		for (i = first; i <= last; i++) {
			Page *p = &t->pages[i];
			int a0, b0, a1, b1, tx, ty;
			if (!tiles_for(t, p, lv[pass], mx[pass], my[pass], &a0, &b0, &a1, &b1)) continue;
			for (ty = b0; ty <= b1; ty++)
				for (tx = a0; tx <= a1; tx++) {
					Job *j = hfind(t, i, lv[pass], tx, ty);
					if (!j || j->state != J_READY || j->fmt == PK_FLAT || j->notex) continue;
					if (j->tex) { tex_touch(j); continue; }
					/* budget plein de textures utiles à cette image : on s'arrête là */
					if (gpu_bytes + j->bytes > gpu_budget && (!lru_tail || lru_tail->tex_frame == frame_id)) return;
					if (!promote(j, 0)) return;
				}
		}
	}
}

void core_draw(void)
{
	frame_id++;
	promo_count = promo_more = 0;
	autoscroll_step();
	if (sel_dirty) { sel_dirty = 0; update_selection(); }
	find_step();
	if (view_dirty || need_schedule) {
		view_dirty = need_schedule = 0;
		schedule();
	}
	gfx_begin(win_w, win_h, BG_COLOR);
	gfx_origin(0, (float)bar_h);
	if (!on_home() && home_textures) home_free_textures();
	if (has_doc()) {
		promo_deadline = platform_time() + 0.010;
		draw_pages();
		warm_textures();
	}
	draw_overlays();
	gfx_origin(0, 0);
	draw_tabbar();
	draw_tooltip();
	gfx_end();
	gpu_trim();
	if (promo_force > 0) promo_force--;
	dirty = find_more || promo_more;   /* recherche ou envoi de textures pas finis : on continue à l'image suivante */
}

int core_dirty(void)
{
	return dirty || view_dirty || need_schedule || auto_active();
}

int core_timeout_ms(void)
{
	double t = platform_time();
	int ms = -1;
	if (toast[0] && t < toast_until) ms = (int)((toast_until - t) * 1000) + 20;
	else if (toast[0]) { toast[0] = 0; dirty = 1; }
	if (hover != HIT_NONE && !drag && t - hover_since < 0.5) {
		int h = (int)((0.5 - (t - hover_since)) * 1000) + 20;
		if (ms < 0 || h < ms) ms = h;
	}
	if (on_home() && home_hover >= HH_CARD && home_hover < HH_REMOVE && t - home_hover_since < 0.6) {
		int h = (int)((0.6 - (t - home_hover_since)) * 1000) + 20;
		if (ms < 0 || h < ms) ms = h;
	}
	if (find_active() && find_due > 0) {
		int h = t < find_due ? (int)((find_due - t) * 1000) + 5 : 1;
		if (ms < 0 || h < ms) ms = h;
	}
	return ms;
}

/* ---------- onglets : ouverture / fermeture / activation ---------- */

static void update_title(void)
{
	char buf[1024];
	if (T && T->name)
		snprintf(buf, sizeof buf, "%s \xe2\x80\x94 Lire", T->name);
	else
		snprintf(buf, sizeof buf, "Lire");
	platform_set_title(buf);
}

static void activate(int idx)
{
	if (idx < 0 || idx >= ntabs) return;
	if (T && tabs[idx] != T) { clear_selection(); if (find_tab) find_close(); }
	if (T && tabs[idx] != T) {
		stop_tab_work(T);
		trim_tab(T);
	}
	active = idx;
	T = tabs[idx];
	promo_force = 2;   /* retour sur un onglet : ses tuiles à l'écran retrouvent leur texture d'un coup */
	input_mode = T->need_password ? INPUT_PASSWORD : INPUT_NONE;
	memset(input_buf, 0, sizeof input_buf);
	drag = DRAG_NONE;
	ensure_tab_visible = 1;
	sync_view();
	update_title();
	view_dirty = need_schedule = dirty = 1;
	mutex_lock(&mu);
	cond_broadcast(&cv_load);
	mutex_unlock(&mu);
}

static void remember_closed(const char *path)
{
	int k;
	if (!path) return;
	if (nclosed == MAX_CLOSED) {
		free(closed_paths[0]);
		for (k = 1; k < MAX_CLOSED; k++) closed_paths[k - 1] = closed_paths[k];
		nclosed--;
	}
	closed_paths[nclosed++] = strdup(path);
}

static void close_tab(int idx)
{
	Tab *t;
	int k, was_active = idx == active;
	if (idx < 0 || idx >= ntabs) return;
	t = tabs[idx];
	if (sel_tab == t) clear_selection();
	if (find_tab == t) find_close();
	quiesce();
	mutex_lock(&mu);
	thumb_enqueue(t);   /* fermé très vite : la miniature se fait quand même */
	mutex_unlock(&mu);
	if (t->doc && !t->need_password) remember_closed(t->path);
	if (was_active) T = NULL;
	tab_free(t);
	for (k = idx + 1; k < ntabs; k++) tabs[k - 1] = tabs[k];
	ntabs--;
	if (ntabs == 0) {
		active = -1;
		T = NULL;
		input_mode = INPUT_NONE;
		update_title();
	} else if (was_active) {
		active = -1;
		activate(idx < ntabs ? idx : ntabs - 1);
	} else if (idx < active) {
		active--;
	}
	hover = HIT_NONE;
	resume();
	view_dirty = need_schedule = dirty = 1;
}

/* Lit le nombre et la taille des pages, puis choisit la vue initiale (onglet actif). */
static int finish_open(void)
{
	Tab *t = T;
	pdf_document *pdf = NULL;
	int i, tree = 0;
	fz_var(tree);
	fz_var(i);
	fz_var(pdf);
	fz_try(ctx)
		t->npages = fz_count_pages(ctx, t->doc);
	fz_catch(ctx)
		t->npages = 0;
	if (t->npages <= 0) {
		t->npages = 0;
		return -1;
	}
	t->pages = calloc(t->npages, sizeof *t->pages);
	t->rows = calloc(t->npages, sizeof *t->rows);
	t->cur_row = 0;
	t->lq = calloc(t->npages + 8, sizeof *t->lq);
	t->lq_old = calloc(t->npages + 8, sizeof *t->lq_old);
	pdf = pdf_specifics(ctx, t->doc);
	if (pdf) {
		fz_try(ctx) { pdf_load_page_tree(ctx, pdf); tree = 1; }
		fz_catch(ctx) { tree = 0; }
	}
	t->max_page_dim = 0;
	for (i = 0; i < t->npages; i++) {
		fz_rect r = fz_empty_rect;
		fz_try(ctx) {
			if (pdf) {
				fz_rect mb;
				fz_matrix pctm;
				pdf_obj *po = pdf_lookup_page_obj(ctx, pdf, i);
				pdf_page_obj_transform(ctx, po, &mb, &pctm);
				r = fz_transform_rect(mb, pctm);
			} else {
				fz_page *pg = fz_load_page(ctx, t->doc, i);
				r = fz_bound_page(ctx, pg);
				fz_drop_page(ctx, pg);
			}
		}
		fz_catch(ctx)
			r = fz_empty_rect;
		if (fz_is_empty_rect(r) || r.x1 - r.x0 < 1 || r.y1 - r.y0 < 1)
			r = fz_make_rect(0, 0, 595, 842);
		t->pages[i].bounds = r;
		if (r.x1 - r.x0 > t->max_page_dim) t->max_page_dim = r.x1 - r.x0;
		if (r.y1 - r.y0 > t->max_page_dim) t->max_page_dim = r.y1 - r.y0;
	}
	if (tree) {
		fz_try(ctx) pdf_drop_page_tree(ctx, pdf);
		fz_catch(ctx) {}
	}
	build_rows(t);
	compute_level_limits();
	{
		fz_rect r = rotated_bounds(&t->pages[0], t->rot);
		double w = r.x1 - r.x0, h = r.y1 - r.y0;
		/* plans (grand format ou paysage) : page entière ; documents A4/A3 portrait : pleine largeur */
		int mode = (w > h || h > 1191 * 1.05 || t->npages == 1) ? FIT_PAGE : FIT_WIDTH;
		t->scale = 1;
		t->level = 0;
		layout();
		apply_fit(mode, 0, 0);
	}
	t->synced_vw = vw;
	t->synced_vh = vh;
	t->synced_dpi = dpi;
	read_info(t);
	update_title();
	history_touch(t);
	view_dirty = need_schedule = dirty = 1;
	return 0;
}

static void open_failed(int idx, const char *what)
{
	char msg[400];
	snprintf(msg, sizeof msg, "%s \xc2\xab %s \xc2\xbb", what, tabs[idx]->name);
	close_tab(idx);
	set_toast(msg);
}

static int tab_index(Tab *t)
{
	int i;
	for (i = 0; i < ntabs; i++)
		if (tabs[i] == t) return i;
	return -1;
}

/* Onglet « Accueil » (bouton + ou Ctrl+T) : un seul à la fois ; un fichier ouvert depuis
   cet onglet prend sa place, comme la page « nouvel onglet » d'un navigateur. */
static void new_home_tab(void)
{
	Tab *t;
	int i;
	for (i = 0; i < ntabs; i++)
		if (tabs[i]->home) { activate(i); return; }
	t = calloc(1, sizeof *t);
	t->home = 1;
	t->name = strdup("Accueil");
	t->scale = 1;
	t->fit_mode = FIT_PAGE;
	t->exact_level = INT_MIN;
	t->label_w = -1;
	if (ntabs == tabs_cap) {
		tabs_cap = tabs_cap ? tabs_cap * 2 : 8;
		tabs = realloc(tabs, tabs_cap * sizeof *tabs);
	}
	tabs[ntabs++] = t;
	home_scroll = 0;
	home_hover = HH_NONE;
	home_kbd = 0;
	activate(ntabs - 1);
}

/* le document ouvert (onglet actif) prend la place de l'onglet « Accueil » d'où il a été ouvert */
static void take_home_slot(Tab *home)
{
	int h = home ? tab_index(home) : -1, a;
	Tab *n;
	if (h < 0 || h == active) return;
	close_tab(h);
	a = active;
	if (a < 0 || a <= h) return;
	n = tabs[a];
	memmove(tabs + h + 1, tabs + h, (size_t)(a - h) * sizeof *tabs);
	tabs[h] = n;
	active = h;
	ensure_tab_visible = 1;
	dirty = 1;
}

void core_open(const char *path)
{
	Tab *t, *home = T && T->home ? T : NULL;
	int i;
	fz_document *d = NULL;
	for (i = 0; i < ntabs; i++)
		if (tabs[i]->path && same_path(tabs[i]->path, path)) {
			activate(i);
			take_home_slot(home);   /* déjà ouvert : l'onglet « Accueil » se referme */
			return;
		}
	fz_var(d);
	fz_try(ctx)
		d = fz_open_document(ctx, path);
	fz_catch(ctx) {
		char msg[400];
		snprintf(msg, sizeof msg, "Impossible d'ouvrir \xc2\xab %s \xc2\xbb", base_name(path));
		set_toast(msg);
		return;
	}
	t = calloc(1, sizeof *t);
	t->doc = d;
	t->path = strdup(path);
	t->name = strdup(base_name(path));
	t->scale = 1;
	t->fit_mode = FIT_PAGE;
	t->exact_level = INT_MIN;
	t->two_up = (view_default & VIEW_TWO_UP) != 0;
	t->cover = (view_default & VIEW_COVER) != 0;
	t->continuous = (view_default & VIEW_CONTINUOUS) != 0;
	t->label_w = -1;
	if (ntabs == tabs_cap) {
		tabs_cap = tabs_cap ? tabs_cap * 2 : 8;
		tabs = realloc(tabs, tabs_cap * sizeof *tabs);
	}
	tabs[ntabs++] = t;
	activate(ntabs - 1);
	if (fz_needs_password(ctx, d)) {
		t->need_password = 1;
		input_mode = INPUT_PASSWORD;
		input_buf[0] = 0;
		dirty = 1;
		take_home_slot(home);
		return;
	}
	if (finish_open()) {
		open_failed(active, "Aucune page lisible dans");
		if (home && (i = tab_index(home)) >= 0) activate(i);   /* échec : on reste sur l'accueil */
		return;
	}
	take_home_slot(home);
}

void core_reload(void)
{
	Tab *t = T;
	char *path;
	int old_level, old_rot, old_fit, old_n, cur, idx = active;
	double ox, oy;
	fz_document *d = NULL;
	if (!t || !t->path || t->need_password) return;
	old_level = t->level; old_rot = t->rot; old_fit = t->fit_mode; old_n = t->npages;
	cur = current_page();
	ox = t->sx; oy = t->sy;
	path = strdup(t->path);
	if (sel_tab == t) clear_selection();
	if (find_tab == t) find_close();
	quiesce();
	tab_clear(t);
	fz_var(d);
	fz_try(ctx)
		d = fz_open_document(ctx, path);
	fz_catch(ctx)
		d = NULL;
	free(path);
	resume();
	if (!d) {
		open_failed(idx, "Impossible de recharger");
		return;
	}
	t->doc = d;
	if (fz_needs_password(ctx, d)) {
		t->need_password = 1;
		input_mode = INPUT_PASSWORD;
		return;
	}
	t->rot = old_rot;
	if (finish_open()) {
		open_failed(idx, "Aucune page lisible dans");
		return;
	}
	if (t->npages == old_n) {
		if (old_fit != FIT_NONE) {
			apply_fit(old_fit, cur, 0);
		} else {
			t->fit_mode = FIT_NONE;
			if (!t->continuous) t->cur_row = t->pages[clampi(cur, 0, t->npages - 1)].row;
			set_level(old_level);
			t->sx = ox; t->sy = oy;
			clamp_scroll();
		}
	}
	set_toast("Fichier recharg\xc3\xa9");
	view_dirty = need_schedule = dirty = 1;
}

static void reopen_closed(void)
{
	char *p;
	if (!nclosed) return;
	p = closed_paths[--nclosed];
	core_open(p);
	free(p);
}

static void next_tab(int delta)
{
	if (ntabs > 1) activate(((active + delta) % ntabs + ntabs) % ntabs);
}

/* ---------- saisie ---------- */

static void input_commit(void)
{
	if (input_mode == INPUT_GOTO) {
		int n = atoi(input_buf);
		input_mode = INPUT_NONE;
		if (has_doc() && n >= 1 && n <= T->npages) goto_page(n - 1);
		else if (input_buf[0]) set_toast("Cette page n'existe pas");
	} else if (input_mode == INPUT_PASSWORD && T) {
		if (T->doc && fz_authenticate_password(ctx, T->doc, input_buf)) {
			T->password = strdup(input_buf);   /* pour les instances des autres chargeurs */
			input_mode = INPUT_NONE;
			memset(input_buf, 0, sizeof input_buf);
			T->need_password = 0;
			if (finish_open()) open_failed(active, "Aucune page lisible dans");
		} else {
			set_toast("Mot de passe incorrect");
			input_buf[0] = 0;
		}
	}
	dirty = 1;
}

static void input_cancel(void)
{
	int was_pw = input_mode == INPUT_PASSWORD;
	input_mode = INPUT_NONE;
	memset(input_buf, 0, sizeof input_buf);
	if (was_pw && T && T->need_password) close_tab(active);
	dirty = 1;
}

static void start_goto(const char *initial)
{
	if (!has_doc()) return;
	input_mode = INPUT_GOTO;
	snprintf(input_buf, sizeof input_buf, "%s", initial);
	dirty = 1;
}

static void rotate(int delta)
{
	int cur;
	char msg[64];
	if (!has_doc()) return;
	cur = current_page();
	T->rot = ((T->rot + delta) % 360 + 360) % 360;
	flush_jobs(T);
	compute_level_limits();
	layout();
	if (T->fit_mode != FIT_NONE) apply_fit(T->fit_mode, cur, 0);
	else { set_level(T->level); center_on_page(cur); }
	snprintf(msg, sizeof msg, "Rotation %s : %d\xc2\xb0", delta > 0 ? "horaire" : "antihoraire", T->rot);
	set_toast(msg);
	view_dirty = dirty = 1;
}

/* « Ouvrir avec » : menu des autres logiciels sous le bouton de la barre */
static void open_with(void)
{
	BarLayout L;
	if (!T || !T->path || !T->doc) return;
	bar_layout(&L);
	hover = HIT_NONE;
	drag = DRAG_NONE;
	platform_open_with(T->path, (int)(L.ow_x0 + L.btn_w), bar_h);
	dirty = 1;
}

/* ---------- mode d'affichage ---------- */

static int tab_view_mode(Tab *t)
{
	return (t->two_up ? VIEW_TWO_UP : 0) | (t->cover ? VIEW_COVER : 0) | (t->continuous ? VIEW_CONTINUOUS : 0);
}

int core_view_mode(void) { return view_default; }
void core_set_view_mode(int flags) { view_default = flags & (VIEW_TWO_UP | VIEW_COVER | VIEW_CONTINUOUS); }

/* Change le mode de l'onglet affiché (il devient aussi le mode des prochains fichiers ouverts). */
static void set_view_mode(int flags)
{
	Tab *t = T;
	char msg[160];
	core_set_view_mode(flags);
	snprintf(msg, sizeof msg, "Affichage : %s%s, %s", (flags & VIEW_TWO_UP) ? "deux pages" : "une page",
			(flags & VIEW_TWO_UP) && (flags & VIEW_COVER) ? ", page de garde s\xc3\xa9par\xc3\xa9""e" : "",
			(flags & VIEW_CONTINUOUS) ? "d\xc3\xa9""filement continu" : "page par page");
	if (has_doc() && tab_view_mode(t) != view_default) {
		int cur = current_page();
		t->two_up = (flags & VIEW_TWO_UP) != 0;
		t->cover = (flags & VIEW_COVER) != 0;
		t->continuous = (flags & VIEW_CONTINUOUS) != 0;
		build_rows(t);
		t->cur_row = t->pages[cur].row;
		layout();
		if (t->fit_mode != FIT_NONE) apply_fit(t->fit_mode, cur, 0);
		else center_on_page(cur);
		view_dirty = 1;
	}
	set_toast(msg);
	dirty = 1;
}

/* menu du bouton « Affichage » de la barre */
static void view_menu(void)
{
	static const char *labels[] = {
		"Une page", "Deux pages c\xc3\xb4te \xc3\xa0 c\xc3\xb4te\tD",
		"Page de garde s\xc3\xa9par\xc3\xa9""e (en deux pages)\tMaj+D", NULL,
		"D\xc3\xa9""filement continu\tC", "Page par page\tC",
	};
	int flags[6], m = has_doc() ? tab_view_mode(T) : view_default, r;
	BarLayout L;
	bar_layout(&L);
	flags[0] = (m & VIEW_TWO_UP) ? 0 : MENU_CHECKED;
	flags[1] = (m & VIEW_TWO_UP) ? MENU_CHECKED : 0;
	flags[2] = ((m & VIEW_COVER) ? MENU_TICKED : 0) | ((m & VIEW_TWO_UP) ? 0 : MENU_DISABLED);
	flags[3] = MENU_SEPARATOR;
	flags[4] = (m & VIEW_CONTINUOUS) ? MENU_CHECKED : 0;
	flags[5] = (m & VIEW_CONTINUOUS) ? 0 : MENU_CHECKED;
	hover = HIT_NONE;
	drag = DRAG_NONE;
	r = platform_popup_menu(labels, flags, 6, (int)(L.vm_x0 + L.btn_w), bar_h);
	switch (r) {
	case 0: set_view_mode(m & ~VIEW_TWO_UP); break;
	case 1: set_view_mode(m | VIEW_TWO_UP); break;
	case 2: set_view_mode(m ^ VIEW_COVER); break;
	case 4: set_view_mode(m | VIEW_CONTINUOUS); break;
	case 5: set_view_mode(m & ~VIEW_CONTINUOUS); break;
	}
	dirty = 1;
}

void core_set_wheel_zoom(int on) { wheel_zoom = on; }
int core_wheel_zoom(void) { return wheel_zoom; }

static void toggle_wheel(void)
{
	wheel_zoom = !wheel_zoom;
	set_toast(wheel_zoom ? "Molette : zoom (Ctrl+molette : d\xc3\xa9""filement)"
			: "Molette : d\xc3\xa9""filement (Ctrl+molette : zoom)");
	platform_wheel_mode_changed(wheel_zoom);
}

static void set_hover(int x, int y)
{
	int h = drag ? HIT_NONE : bar_hit(x, y);
	if (h != hover) {
		hover = h;
		hover_since = platform_time();
		dirty = 1;
	}
}

void core_mouse_leave(void)
{
	if (hover != HIT_NONE) { hover = HIT_NONE; dirty = 1; }
	if (home_hover != HH_NONE) { home_hover = HH_NONE; dirty = 1; }
	if (sb_hover != SBH_NONE) { sb_hover = SBH_NONE; dirty = 1; }
	if (link_pg >= 0) { link_pg = -1; dirty = 1; }
}

void core_mouse_down(int btn, int x, int y, int mods)
{
	float a, b, c, d, t0, t1;
	dirty = 1;
	if (show_help) { show_help = 0; return; }
	if (show_props) { show_props = 0; return; }
	if (y < bar_h) {
		int h = bar_hit(x, y);
		hover_since = platform_time() + 3600;   /* pas d'infobulle juste après un clic */
		if (btn == BTN_MIDDLE && h >= HIT_TAB) close_tab((h >= HIT_CLOSE ? h - HIT_CLOSE : h - HIT_TAB));
		else if (btn == BTN_LEFT) {
			if (h >= HIT_CLOSE) close_tab(h - HIT_CLOSE);
			else if (h >= HIT_TAB) activate(h - HIT_TAB);
			else if (h == HIT_PLUS) new_home_tab();
			else if (h == HIT_OPENWITH) open_with();
			else if (h == HIT_VIEW) view_menu();
			else if (h == HIT_PROPS) props_toggle();
			else if (h == HIT_ROT_CCW) rotate(-90);
			else if (h == HIT_ROT_CW) rotate(90);
		}
		return;
	}
	y -= bar_h;
	mx = x; my = y;
	if (input_mode == INPUT_GOTO) input_cancel();
	if (input_mode == INPUT_PASSWORD) return;
	{
		int fh = find_bar_hit(x, y);
		if (fh) {
			if (btn == BTN_LEFT) {
				if (fh == 1) find_move(-1);
				else if (fh == 2) find_move(1);
				else if (fh == 3) find_close();
				else if (fh == 5) {   /* clic dans le champ : place le curseur (Maj : étend la sélection) ; glisser sélectionne */
					find_caret(find_pos_at(x, 1), mods & LMOD_SHIFT);
					drag = DRAG_FIND;
					drag_btn = btn;
				}
			}
			return;
		}
	}
	if (on_home()) { home_mouse_down(btn, x, y); return; }
	if (!has_doc()) {
		if (btn == BTN_LEFT) platform_open_dialog();
		return;
	}
	if (btn == BTN_LEFT) {
		if (vbar(&a, &b, &c, &d, &t0, &t1) && x >= a && y >= b && y < d) {
			if (y >= t0 && y < t1) { drag = DRAG_VBAR; drag_btn = btn; drag_off = y - t0; }
			else { T->sy += (y < t0 ? -0.9 : 0.9) * vh; clamp_scroll(); view_dirty = 1; }
			return;
		}
		if (hbar(&a, &b, &c, &d, &t0, &t1) && y >= b && x >= a && x < c) {
			if (x >= t0 && x < t1) { drag = DRAG_HBAR; drag_btn = btn; drag_off = x - t0; }
			else { T->sx += (x < t0 ? -0.9 : 0.9) * vw; clamp_scroll(); view_dirty = 1; }
			return;
		}
	}
	if (btn == BTN_LEFT) {
		fz_point pt;
		int i;
		int lp, lx;
		/* un lien est suivi au relâchement si la souris n'a pas bougé (sinon : déplacement de la vue) */
		if (!(mods & LMOD_SHIFT) && link_at(x, y, &lp, &lx)) {
			clear_selection();
			press_tab = T; press_pg = lp; press_ix = lx;
			drag = DRAG_PAN; drag_btn = btn; mx0 = x; my0 = y;
			return;
		}
		/* comme Acrobat : sur du texte, le clic gauche sélectionne ; ailleurs, il déplace la vue */
		if (text_at(x, y) && view_to_page(x, y, &i, &pt, 0)) {
			if ((mods & LMOD_SHIFT) && sel_on && sel_tab == T && sel_page == i) {
				sel_b = pt;                 /* Maj+clic : étend la sélection */
				sel_moved = 1;
			} else {
				sel_on = 1;
				sel_tab = T;
				sel_page = i;
				sel_a = sel_b = pt;
				sel_moved = 0;
			}
			update_selection();
			drag = DRAG_SELECT; drag_btn = btn; mx0 = x; my0 = y;
			return;
		}
		clear_selection();
		drag = DRAG_PAN; drag_btn = btn; mx0 = x; my0 = y;
	}
	else if (btn == BTN_MIDDLE) { drag = DRAG_AUTO; drag_btn = btn; mx0 = x; my0 = y; auto_last = platform_time(); }
	else if (btn == BTN_RIGHT) { drag = DRAG_ZOOM; drag_btn = btn; mx0 = x; my0 = y; }
}

/* position (x, y) de la vue sur les barres de défilement : SBH_* */
static int sb_hit(int x, int y)
{
	float a, b, c, d, t0, t1;
	if (y < 0 || !has_doc() || input_mode == INPUT_PASSWORD || show_help || show_props) return SBH_NONE;
	if (vbar(&a, &b, &c, &d, &t0, &t1) && x >= a && y >= b && y < d) return y >= t0 && y < t1 ? SBH_VTHUMB : SBH_VTRACK;
	if (hbar(&a, &b, &c, &d, &t0, &t1) && y >= b && x >= a && x < c) return x >= t0 && x < t1 ? SBH_HTHUMB : SBH_HTRACK;
	return SBH_NONE;
}

void core_mouse_move(int x, int y, int mods)
{
	int dx, dy;
	float a, b, c, d, t0, t1;
	(void)mods;
	set_hover(x, y);
	y -= bar_h;
	dx = x - mx; dy = y - my;
	mx = x; my = y;
	if (on_home()) { home_mouse_move(x, y); return; }
	if (!has_doc()) return;
	switch (drag) {
	case DRAG_PAN:
		if (dx || dy) {
			T->sx -= dx; T->sy -= dy;
			clamp_scroll();
			view_dirty = dirty = 1;
		}
		break;
	case DRAG_ZOOM:
	case DRAG_AUTO:
		dirty = 1;
		break;
	case DRAG_FIND:
		if (input_mode == INPUT_FIND) find_caret(find_pos_at(x, 1), 1);
		break;
	case DRAG_SELECT: {
		fz_point pt;
		int i;
		if (abs(x - mx0) + abs(y - my0) > 2) sel_moved = 1;
		if (sel_moved && view_to_page(x, y, &i, &pt, 1)) {
			sel_b = pt;
			sel_dirty = dirty = 1;   /* recalculé une fois par image (pages très chargées en texte) */
		}
		break;
	}
	case DRAG_NONE: {
		int fh = y >= 0 ? find_bar_hit(x, y) : 0, nh = fh >= 4 ? 0 : fh, sh = sb_hit(x, y);
		if (nh != find_hover) { find_hover = nh; dirty = 1; }
		if (sh != sb_hover || (sh == SBH_VTRACK && y != sb_hover_y)) { sb_hover = sh; sb_hover_y = y; dirty = 1; }
		if (y >= 0 && !fh && !sh) {
			int ht = text_at(x, y), lp = -1, lx = 0;
			if (ht != hover_text) hover_text = ht;
			if (!show_help && !show_props && input_mode != INPUT_PASSWORD) link_at(x, y, &lp, &lx);
			if (lp != link_pg || lx != link_ix || (lp >= 0 && link_tab != T)) {
				link_tab = T; link_pg = lp; link_ix = lx;
				dirty = 1;
			}
		} else {
			hover_text = 0;
			if (link_pg >= 0) { link_pg = -1; dirty = 1; }
		}
		break;
	}
	case DRAG_VBAR:
		if (vbar(&a, &b, &c, &d, &t0, &t1)) {
			double len = d - b, th = t1 - t0;
			T->sy = (y - drag_off - b) / fmax(len - th, 1) * (T->ch - vh);
			clamp_scroll();
			view_dirty = dirty = 1;
		}
		break;
	case DRAG_HBAR:
		if (hbar(&a, &b, &c, &d, &t0, &t1)) {
			double len = c - a, th = t1 - t0;
			T->sx = (x - drag_off - a) / fmax(len - th, 1) * (T->cw - vw);
			clamp_scroll();
			view_dirty = dirty = 1;
		}
		break;
	}
}

void core_mouse_up(int btn, int x, int y, int mods)
{
	(void)mods;
	y -= bar_h;
	mx = x; my = y;
	if (!drag || btn != drag_btn) return;
	if (drag == DRAG_ZOOM && has_doc()) {
		double x0 = mx0 < x ? mx0 : x, x1 = mx0 < x ? x : mx0;
		double y0 = my0 < y ? my0 : y, y1 = my0 < y ? y : my0;
		if (x1 - x0 >= 8 && y1 - y0 >= 8) {
			double f = fmin(vw / (x1 - x0), vh / (y1 - y0));
			double cxs = (x0 + x1) / 2, cys = (y0 + y1) / 2;
			T->fit_mode = FIT_NONE;
			zoom_at(T->level + (int)floor(LPO * log2(f)), cxs, cys);
			T->exact_level = T->level;
			T->sx += cxs - vw / 2.0;
			T->sy += cys - vh / 2.0;
			clamp_scroll();
		}
	}
	if (drag == DRAG_SELECT && !sel_moved) clear_selection();   /* simple clic sur du texte : désélectionne */
	if (drag == DRAG_PAN && press_pg >= 0) {
		PLink *l = abs(x - mx0) + abs(y - my0) <= 4 ? get_link(press_tab, press_pg, press_ix) : NULL;
		press_pg = -1;
		drag = DRAG_NONE;
		if (l) follow_link(l);
		link_pg = -1;
	}
	drag = DRAG_NONE;
	view_dirty = dirty = 1;
}

/* double-clic gauche : sélectionne le mot sous le curseur ; 0 si pas de texte (clic ordinaire) */
int core_mouse_double(int btn, int x, int y, int mods)
{
	(void)mods;
	if (btn == BTN_LEFT && y >= bar_h && find_bar_hit(x, y - bar_h) == 5) {
		/* double-clic dans le champ de recherche : le mot (ou la suite d'espaces) sous le curseur */
		int p = find_pos_at(x, 0), a, b, w;
		if (!find_q[p]) p = utf8_prev(find_q, p);   /* après la fin du texte : son dernier caractère */
		w = find_q[p] ? find_word_char(p) : 0;
		a = b = p;
		while (a > 0 && find_word_char(utf8_prev(find_q, a)) == w) a = utf8_prev(find_q, a);
		while (find_q[b] && find_word_char(b) == w) b = utf8_next(find_q, b);
		find_anchor = a;
		find_cur = b;
		mx = x; my = y - bar_h;
		drag = DRAG_NONE;
		dirty = 1;
		return 1;
	}
	if (btn != BTN_LEFT || y < bar_h || !has_doc() || input_mode != INPUT_NONE) return 0;
	y -= bar_h;
	{
		int lp, lx;
		if (link_at(x, y, &lp, &lx)) {   /* second clic sur un lien : déjà suivi au premier */
			mx = x; my = y;
			drag = DRAG_NONE;
			return 1;
		}
	}
	if (!text_at(x, y)) return 0;
	select_unit(x, y, FZ_SELECT_WORDS);
	mx = x; my = y;
	drag = DRAG_NONE;
	dirty = 1;
	return 1;
}

void core_wheel(float dy, float dx, int x, int y, int mods)
{
	int zoom = (mods & LMOD_CTRL) ? !wheel_zoom : wheel_zoom;
	dirty = 1;
	if (show_help) { show_help = 0; return; }
	if (show_props) { props_scroll -= dy * 3; return; }
	if (y < bar_h) {   /* molette sur la barre : défile les onglets s'ils débordent */
		tab_scroll -= (dy + dx) * 60 * ui;
		return;
	}
	y -= bar_h;
	if (on_home()) {
		home_scroll -= dy * 110 * ui;
		home_clamp_scroll();
		home_mouse_move(x, y);
		return;
	}
	if (!has_doc() || drag == DRAG_ZOOM) return;
	if (zoom && dy != 0) {
		zoom_step(dy, x, y);
		return;
	}
	if (mods & LMOD_SHIFT) { dx = -dy; dy = 0; }
	T->sx += dx * 110 * ui;
	scroll_y(-dy * 110 * ui);
}

void core_key(int key, int mods)
{
	int ctrl = mods & LMOD_CTRL, shift = mods & LMOD_SHIFT, cur;
	Row *row;
	dirty = 1;
	/* raccourcis globaux (onglets, fichiers), actifs même pendant une saisie */
	if (ctrl) {
		switch (key) {
		case K_TAB: next_tab(shift ? -1 : 1); return;
		case K_PGDN: next_tab(1); return;
		case K_PGUP: next_tab(-1); return;
		case 'W': case K_F4: if (T) close_tab(active); return;
		case 'T': if (shift) reopen_closed(); else new_home_tab(); return;
		case 'O': if (shift) open_with(); else platform_open_dialog(); return;
		case 'F': if (input_mode != INPUT_PASSWORD) { if (input_mode == INPUT_GOTO) input_mode = INPUT_NONE; find_open(); } return;
		case 'V':
			if (input_mode == INPUT_FIND) {
				char *c = platform_get_clipboard();
				if (c) {
					char *nl = strpbrk(c, "\r\n"), *tb;
					if (nl) *nl = 0;                         /* première ligne seulement */
					for (tb = c; *tb; tb++) if (*tb == '\t') *tb = ' ';
					if (find_insert(c, strlen(c))) find_edited();   /* au curseur, à la place de la sélection */
					free(c);
				}
				return;
			}
			break;
		case 'Q': platform_quit(); return;
		}
	}
	if (key == K_F3 && input_mode != INPUT_PASSWORD) {
		if (!find_active()) { find_open(); find_want = shift ? -1 : 1; }
		else find_move(shift ? -1 : 1);
		return;
	}
	if (input_mode == INPUT_FIND) {
		/* champ de saisie : ← → Début Fin déplacent le curseur (Ctrl : par mot, Maj : sélection),
		   Retour arrière et Suppr effacent (Ctrl : un mot) ; ↑ ↓ Page préc./suiv. font défiler le document */
		int n = (int)strlen(find_q), alt = mods & LMOD_ALT;
		int a = find_cur < find_anchor ? find_cur : find_anchor, b = find_cur < find_anchor ? find_anchor : find_cur;
		if (key == K_ENTER) {
			find_anchor = find_cur;   /* la frappe suivante s'ajoute au texte */
			if (find_active()) {
				if (find_due > platform_time()) find_due = 0;   /* lance tout de suite */
				find_move(shift ? -1 : 1);
			}
		} else if (key == K_ESC) {
			find_close();
		} else if (key == K_BACKSPACE || key == K_DELETE) {
			if (a == b)
				find_anchor = key == K_BACKSPACE ? (ctrl ? find_word_left(find_cur) : utf8_prev(find_q, find_cur))
				                                 : (ctrl ? find_word_right(find_cur) : utf8_next(find_q, find_cur));
			if (find_insert("", 0)) find_edited();
		} else if ((key == K_LEFT || key == K_RIGHT) && !alt) {
			int p;
			if (a != b && !shift) p = key == K_LEFT ? a : b;   /* sélection : le curseur va à son bord */
			else if (key == K_LEFT) p = ctrl ? find_word_left(find_cur) : utf8_prev(find_q, find_cur);
			else p = ctrl ? find_word_right(find_cur) : utf8_next(find_q, find_cur);
			find_caret(p, shift);
		} else if ((key == K_HOME || key == K_END) && !ctrl) {
			find_caret(key == K_HOME ? 0 : n, shift);
		} else if (ctrl && key == 'A') {
			find_anchor = 0;
			find_cur = n;
		} else if (ctrl && (key == 'C' || key == 'X') && a != b && !(sel_on && sel_tab == T)) {
			/* copie du texte sélectionné dans le champ (une sélection dans le document passe avant) */
			char t[sizeof find_q];
			memcpy(t, find_q + a, b - a);
			t[b - a] = 0;
			platform_set_clipboard(t);
			if (key == 'X' && find_insert("", 0)) find_edited();
		} else if (key == K_PGDN || key == K_PGUP || key == K_UP || key == K_DOWN || key == K_LEFT) {
			int m = input_mode;   /* la navigation reste possible, barre ouverte (et Alt+← pour revenir) */
			input_mode = INPUT_NONE;
			core_key(key, mods);
			input_mode = m;
		} else if (ctrl || key == K_F1 || key == K_F5 || key == K_F11) {
			/* zoom, rotation, copie, plein écran… restent disponibles, barre ouverte */
			if (ctrl && key == 'G') find_close();
			goto shortcuts;
		}
		return;
	}
	if (input_mode != INPUT_NONE) {
		if (key == K_ENTER) input_commit();
		else if (key == K_ESC) input_cancel();
		else if (key == K_BACKSPACE) {
			int n = (int)strlen(input_buf);
			while (n > 0 && (input_buf[n - 1] & 0xc0) == 0x80) n--;
			if (n > 0) n--;
			input_buf[n] = 0;
		}
		return;
	}
shortcuts:
	if (show_help && (key == K_ESC || key == K_F1)) { show_help = 0; return; }
	if (show_props) {
		switch (key) {
		case K_ESC: show_props = 0; return;
		case K_UP: props_scroll -= 1; return;
		case K_DOWN: props_scroll += 1; return;
		case K_PGUP: props_scroll -= 10; return;
		case K_PGDN: props_scroll += 10; return;
		case K_HOME: props_scroll = 0; return;
		case K_END: props_scroll = 1e9; return;
		}
		if (ctrl && key == 'C') { props_copy(); return; }
		if (!(ctrl && key == 'D')) show_props = 0;   /* toute autre touche ferme le panneau, puis agit */
	}
	if (ctrl) {
		switch (key) {
		case 'G': start_goto(""); return;
		case 'D': props_toggle(); return;
		case 'C': copy_selection(); return;
		case 'A': select_all(); return;
		case '0': apply_fit(FIT_PAGE, current_page(), 0); return;
		case '1':
			if (has_doc()) {
				T->fit_mode = FIT_NONE;
				zoom_at((int)lround(LPO * log2(dpi / 72.0)), vw / 2.0, vh / 2.0);
				T->exact_level = T->level;
			}
			return;
		case '2': apply_fit(FIT_WIDTH, current_page(), 1); return;
		case K_PLUS: if (shift) rotate(90); else zoom_step(1, vw / 2.0, vh / 2.0); return;
		case K_MINUS: if (shift) rotate(-90); else zoom_step(-1, vw / 2.0, vh / 2.0); return;
		case K_HOME: goto_page(0); return;
		case K_END: if (has_doc()) goto_page(T->npages - 1); return;
		}
	}
	switch (key) {
	case K_F1: show_help = !show_help; return;
	case K_F5: core_reload(); return;
	case K_F11: platform_toggle_fullscreen(); return;
	case K_ESC: show_help = 0; toast[0] = 0; clear_selection(); return;
	}
	if (on_home()) { home_key(key); return; }
	if (!has_doc()) return;
	if (key == K_BACKSPACE || (key == K_LEFT && (mods & LMOD_ALT))) { go_back(); return; }
	cur = current_page();
	row = &T->rows[T->pages[cur].row];
	switch (key) {
	case K_PGUP:
		if (row->h + 2 * gap > vh && T->sy > row->top - gap + 2) {
			T->sy = row->top - gap;
			clamp_scroll();
			view_dirty = 1;
		} else if (T->pages[cur].row > 0) goto_row(T->pages[cur].row - 1);
		break;
	case K_PGDN: if (T->pages[cur].row < T->nrows - 1) goto_row(T->pages[cur].row + 1); break;
	case K_HOME: goto_page(0); break;
	case K_END: goto_page(T->npages - 1); break;
	case K_UP: scroll_y(-60 * ui); break;
	case K_DOWN: scroll_y(60 * ui); break;
	case K_LEFT:
		if (T->cw <= vw) { if (T->pages[cur].row > 0) goto_row(T->pages[cur].row - 1); }
		else { T->sx -= 60 * ui; clamp_scroll(); view_dirty = 1; }
		break;
	case K_RIGHT:
		if (T->cw <= vw) { if (T->pages[cur].row < T->nrows - 1) goto_row(T->pages[cur].row + 1); }
		else { T->sx += 60 * ui; clamp_scroll(); view_dirty = 1; }
		break;
	case K_SPACE: scroll_y((shift ? -0.9 : 0.9) * vh); break;
	case K_PLUS: zoom_step(1, vw / 2.0, vh / 2.0); break;
	case K_MINUS: zoom_step(-1, vw / 2.0, vh / 2.0); break;
	}
}

void core_char(unsigned c)
{
	dirty = 1;
	if (input_mode == INPUT_GOTO) {
		size_t n = strlen(input_buf);
		if (c >= '0' && c <= '9' && n < 9) { input_buf[n] = (char)c; input_buf[n + 1] = 0; }
		return;
	}
	if (input_mode == INPUT_FIND) {
		char tmp[8];
		if (c < 32 || c == 127) return;   /* 127 : Ctrl+Retour arrière */
		if (find_insert(tmp, fz_runetochar(tmp, (int)c))) find_edited();   /* au curseur, à la place de la sélection */
		return;
	}
	if (input_mode == INPUT_PASSWORD) {
		size_t n = strlen(input_buf);
		if (c >= 32 && c != 127 && n + 4 < sizeof input_buf) {
			char tmp[8];
			int k = fz_runetochar(tmp, (int)c);
			memcpy(input_buf + n, tmp, k);
			input_buf[n + k] = 0;
		}
		return;
	}
	if (show_help && c != 'h' && c != 'H' && c != '?') { show_help = 0; }
	show_props = 0;
	switch (c) {
	case 'h': case 'H': case '?': show_help = !show_help; return;
	case 'm': case 'M': toggle_wheel(); return;
	}
	if (!has_doc()) return;
	switch (c) {
	case '+': case '=': zoom_step(1, vw / 2.0, vh / 2.0); break;
	case '-': case '_': zoom_step(-1, vw / 2.0, vh / 2.0); break;
	case 'f': case 'F': apply_fit(FIT_PAGE, current_page(), 0); break;
	case 'l': case 'L': case 'w': case 'W': apply_fit(FIT_WIDTH, current_page(), 1); break;
	case 'r': rotate(90); break;
	case 'R': rotate(-90); break;
	case 'd': set_view_mode(tab_view_mode(T) ^ VIEW_TWO_UP); break;
	case 'D': set_view_mode((tab_view_mode(T) | VIEW_TWO_UP) ^ VIEW_COVER); break;
	case 'c': case 'C': set_view_mode(tab_view_mode(T) ^ VIEW_CONTINUOUS); break;
	default:
		if (c >= '0' && c <= '9') {
			char s[2] = { (char)c, 0 };
			start_goto(s);
		}
	}
}

int core_input_mode(void) { return input_mode; }

int core_cursor(void)
{
	if (drag == DRAG_FIND || (drag == DRAG_NONE && find_bar_hit(mx, my) == 5)) return CUR_TEXT;
	if (drag == DRAG_PAN && press_pg >= 0) return CUR_LINK;
	if (drag == DRAG_PAN) return CUR_HAND;
	if (drag == DRAG_NONE && hover == HIT_NONE && get_link(link_tab, link_pg, link_ix)) return CUR_LINK;
	if (drag == DRAG_AUTO) return CUR_AUTO;
	if (drag == DRAG_SELECT || (drag == DRAG_NONE && hover_text && hover == HIT_NONE)) return CUR_TEXT;
	if (drag == DRAG_ZOOM) return CUR_CROSS;
	return CUR_ARROW;
}

/* ---------- taille, DPI ---------- */

void core_resize(int w, int h)
{
	if (w < 1) w = 1;
	if (h < 1) h = 1;
	if (w == win_w && h == win_h) return;
	win_w = w;
	win_h = h;
	vw = w;
	vh = h - bar_h > 1 ? h - bar_h : 1;
	sync_view();
	view_dirty = dirty = 1;
}

void core_set_dpi(float d)
{
	if (d < 48) d = 48;
	dpi = d;
	ui = d / 96.0f;
	gap = (int)lround(10 * ui);
	sbw = (int)lround(14 * ui);
	bar_h = (int)lround(34 * ui);
	vh = win_h - bar_h > 1 ? win_h - bar_h : 1;
	sync_view();
	view_dirty = dirty = 1;
}

/* ---------- informations ---------- */

int core_page_count(void) { return has_doc() ? T->npages : 0; }
int core_current_page(void) { return current_page(); }
double core_zoom_percent(void) { return T ? T->scale / (dpi / 72.0) * 100.0 : 0; }
int core_tab_count(void) { return ntabs; }
int core_active_tab(void) { return active; }

void core_stats(char *buf, int len)
{
	int k, lists = 0;
	if (!T) { snprintf(buf, len, "aucun onglet"); return; }
	for (k = 0; k < T->npages; k++) if (T->pages[k].lstate == L_READY) lists++;
	snprintf(buf, len, "onglet %d/%d jobs=%d tuiles=%.0fMo nominal (budget %.0f) -> %.1fMo en m\xc3\xa9moire, textures %.1fMo (nominal %.0f/%.0f, %ld envois, attentes rendu %ld / texture %ld) lists=%d (%.1fMo) zoom=%.1f%% niveau=%d rendu=%d page=%d/%d rot=%d",
			active + 1, ntabs, T->njobs, tex_total / 1048576.0, tex_budget / 1048576.0, pk_total / 1048576.0,
			gpu_real / 1048576.0, gpu_bytes / 1048576.0, gpu_budget / 1048576.0, st_promos, st_wait_render, st_wait_tex, lists,
			T->list_bytes / 1048576.0, core_zoom_percent(), T->level, render_level(T, T->level), current_page() + 1, T->npages, T->rot);
}

/* ---------- initialisation ---------- */

int core_init(int nthreads)
{
	int i;
	for (i = 0; i < FZ_LOCK_MAX; i++) mutex_init(&fzmu[i]);
	mutex_init(&mu);
	cond_init(&cv_work);
	cond_init(&cv_load);
	cond_init(&cv_idle);
	fzlocks.user = NULL;
	fzlocks.lock = lock_fz;
	fzlocks.unlock = unlock_fz;
	ctx = fz_new_context(NULL, &fzlocks, (size_t)512 << 20);
	if (!ctx) return -1;
	fz_register_document_handlers(ctx);
	/* Gestion des couleurs ICC désactivée : rendu nettement plus rapide,
	   différence de teinte imperceptible sur des plans. */
	fz_disable_icc(ctx);
	/* Lissage des traits sur 64 niveaux (au lieu de 256) : visuellement identique
	   sur des plans, ~1,6x plus rapide. Le texte garde le lissage maximal. */
	fz_set_graphics_aa_level(ctx, 6);
	fz_set_text_aa_level(ctx, 8);
	fz_try(ctx) {
		font_regular = fz_new_base14_font(ctx, "Helvetica");
		font_bold = fz_new_base14_font(ctx, "Helvetica-Bold");
	}
	fz_catch(ctx) return -1;
	history_load();   /* fichiers récents de la page d'accueil */

	{
		/* Budgets proportionnels à la RAM : plus il y en a, plus on garde de tuiles
		   calculées (zoom/déplacement instantanés) et de pages analysées.
		   8 Go -> 800 tuiles et 1 Go de pages ; 32 Go -> 1500 tuiles et 3 Go.
		   Le budget de tuiles est compté en taille nominale (1 Mo par tuile de 512 px) ;
		   compressées, elles occupent en réalité 4 à 30 fois moins (voir pack_pixmap). */
		unsigned long long ram = ram_bytes();
		const char *e = getenv("LIRE_TEX_MB");
		tex_budget = (size_t)fmin(fmax(ram / 10.0, 256.0 * (1 << 20)), 1536.0 * (1 << 20));
		list_budget = (size_t)fmin(fmax(ram / 8.0, 256.0 * (1 << 20)), 3072.0 * (1 << 20));
		if (e && atoi(e) > 0) tex_budget = (size_t)atoi(e) << 20;
		if ((e = getenv("LIRE_GPU_MB")) && atoi(e) > 0) gpu_budget_fixed = (size_t)atoi(e) << 20;
		if ((e = getenv("LIRE_LIST_MB")) && atoi(e) > 0) list_budget = (size_t)atoi(e) << 20;
	}
	if (nthreads <= 0) nthreads = cpu_count() - 1;
	nworkers = clampi(nthreads, 1, MAX_WORKERS);
	nloaders = clampi(cpu_count() / 4, 1, MAX_LOADERS);
	if (getenv("LIRE_LOADERS")) nloaders = clampi(atoi(getenv("LIRE_LOADERS")), 1, MAX_LOADERS);
	for (i = 0; i < nloaders; i++) {
		lctx[i] = fz_clone_context(ctx);
		loader_page[i] = -1;
	}
	for (i = 0; i < nworkers; i++) {
		wctx[i] = fz_clone_context(ctx);
		fz_set_graphics_aa_level(wctx[i], 6);
		fz_set_text_aa_level(wctx[i], 8);
	}
	for (i = 0; i < nloaders; i++)
		thread_create(&th_loader[i], loader_main, (void *)(intptr_t)i, 1, 16 << 20);
	for (i = 0; i < nworkers; i++)
		thread_create(&th_workers[i], worker_main, (void *)(intptr_t)i, 1, 4 << 20);
	update_title();
	return 0;
}

/* Sortie rapide : interrompt les rendus et attend que les threads soient au repos
   (aucun verrou tenu) ; la libération mémoire est laissée au système. */
void core_quick_exit(void)
{
	quiesce();
}

void core_shutdown(void)
{
	int i;
	quiesce();
	T = NULL;
	for (i = 0; i < ntabs; i++) tab_free(tabs[i]);
	ntabs = 0;
	active = -1;
	free(tabs);
	tabs = NULL;
	mutex_lock(&mu);
	quit = 1;
	thumb_cookie.abort = 1;
	cond_broadcast(&cv_work);
	cond_broadcast(&cv_load);
	mutex_unlock(&mu);
	for (i = 0; i < nloaders; i++) thread_join(th_loader[i]);
	{
		ThumbJob *lists[2] = { thumb_q, thumb_done_q }, *j;
		for (i = 0; i < 2; i++)
			while ((j = lists[i])) {
				lists[i] = j->next;
				fz_drop_display_list(ctx, j->list);
				fz_drop_buffer(ctx, j->png);
				free(j->path);
				free(j);
			}
		thumb_q = thumb_done_q = NULL;
	}
	for (i = 0; i < nworkers; i++) thread_join(th_workers[i]);
	for (i = 0; i < nworkers; i++) fz_drop_context(wctx[i]);
	for (i = 0; i < nloaders; i++) fz_drop_context(lctx[i]);
	for (i = 0; i < NTEXT; i++)
		if (texts[i].tex) gfx_tex_free(texts[i].tex);
	if (icon_rot[0]) gfx_tex_free(icon_rot[0]);
	if (icon_rot[1]) gfx_tex_free(icon_rot[1]);
	if (icon_auto) gfx_tex_free(icon_auto);
	if (icon_open) gfx_tex_free(icon_open);
	if (icon_view) gfx_tex_free(icon_view);
	for (i = 0; i < nclosed; i++) free(closed_paths[i]);
	for (i = 0; i < nrecent; i++) recent_free(&recents[i]);
	free(recents);
	recents = NULL;
	nrecent = 0;
	fz_drop_font(ctx, font_regular);
	fz_drop_font(ctx, font_bold);
	free(wq.v);
	free(wq_next.v);
	fz_drop_context(ctx);
}
