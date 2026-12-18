/* harness.c — banc de test sans fenêtre : pilote le moteur, mesure les temps, enregistre des captures */
#include "../src/core.h"
#include "../src/gfx.h"
#include <mupdf/fitz.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <sys/stat.h>
#include <unistd.h>

extern int soft_enabled;
extern long soft_tex_bytes;
unsigned char *soft_framebuffer(int *w, int *h);

static pthread_mutex_t wm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wc = PTHREAD_COND_INITIALIZER;
static int woken;
static const char *outdir = ".";
static int W = 1600, H = 1000;

void platform_wake(void)
{
	pthread_mutex_lock(&wm);
	woken = 1;
	pthread_cond_signal(&wc);
	pthread_mutex_unlock(&wm);
}
void platform_set_title(const char *s) { printf("  [titre] %s\n", s); }
void platform_open_dialog(void) {}
int platform_popup_menu(const char *const *l, const int *f, int n, int x, int y) { (void)l; (void)f; (void)n; (void)x; (void)y; return -1; }
char last_clipboard[4096];
void platform_set_clipboard(const char *t) { snprintf(last_clipboard, sizeof last_clipboard, "%s", t); }
char paste_buf[256];
char *platform_get_clipboard(void) { return paste_buf[0] ? strdup(paste_buf) : NULL; }
void platform_open_with(const char *p, int x, int y) { printf("  [ouvrir avec] %s (bouton %d,%d)\n", p, x, y); }
void platform_toggle_fullscreen(void) {}
void platform_quit(void) {}
void platform_wheel_mode_changed(int z) { (void)z; }
/* page d'accueil : menu contextuel piloté par le test, fichiers sous LIRE_DATA */
int ctx_menu_answer = -1;
int platform_context_menu(const char *const *l, const int *f, int n, int x, int y)
{
	int i, r = ctx_menu_answer;
	printf("  [menu contextuel en %d,%d]", x, y);
	for (i = 0; i < n; i++) if (!(f[i] & 4)) printf(" %d:%s", i, l[i]);
	printf(" -> %d\n", r);
	ctx_menu_answer = -1;
	return r;
}
void platform_show_in_folder(const char *p) { printf("  [afficher dans le dossier] %s\n", p); }
void platform_open_url(const char *u) { printf("  [navigateur] %s\n", u); }
static char data_dir[1024];
const char *platform_data_dir(void)
{
	if (!data_dir[0]) {
		char sub[1100];
		const char *e = getenv("LIRE_DATA");
		snprintf(data_dir, sizeof data_dir, "%s", e && *e ? e : "/tmp/lire-test-data");
		mkdir(data_dir, 0755);
		snprintf(sub, sizeof sub, "%s/miniatures", data_dir);
		mkdir(sub, 0755);
	}
	return data_dir;
}
int platform_file_info(const char *path, long long *size, long long *mtime)
{
	struct stat st;
	if (stat(path, &st) || !S_ISREG(st.st_mode)) return 0;
	*size = st.st_size;
	*mtime = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
	return 1;
}
char *platform_read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	char *b;
	long n;
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
	b = malloc(n + 1);
	*len = fread(b, 1, n, f);
	b[*len] = 0;
	fclose(f);
	return b;
}
int platform_write_file(const char *path, const void *data, size_t len)
{
	char tmp[1200];
	FILE *f;
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	f = fopen(tmp, "wb");
	if (!f) return 0;
	if (fwrite(data, 1, len, f) != len) { fclose(f); unlink(tmp); return 0; }
	fclose(f);
	return rename(tmp, path) == 0;
}
void platform_remove_file(const char *path) { unlink(path); }

double platform_time(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static long rss_mb(void)
{
	long a = 0, b = 0;
	FILE *f = fopen("/proc/self/statm", "r");
	if (f) { if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0; fclose(f); }
	return b * 4096 / 1048576;
}

/* même empreinte que core.c (nom du fichier de miniature) */
static void thumb_path_for_test(const char *path, char *buf, size_t n)
{
	unsigned long long h = 1469598103934665603ull;
	const char *q;
	for (q = path; *q; q++) {
		int c = *q == '\\' ? '/' : tolower((unsigned char)*q);
		h = (h ^ (unsigned char)c) * 1099511628211ull;
	}
	snprintf(buf, n, "%s/miniatures/%016llx.png", platform_data_dir(), h);
}

static void wait_wake(double timeout)
{
	struct timespec ts;
	pthread_mutex_lock(&wm);
	if (!woken) {
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += (long)(timeout * 1e9);
		ts.tv_sec += ts.tv_nsec / 1000000000;
		ts.tv_nsec %= 1000000000;
		pthread_cond_timedwait(&wc, &wm, &ts);
	}
	woken = 0;
	pthread_mutex_unlock(&wm);
}

static void save(const char *name)
{
	int w, h;
	unsigned char *fb;
	char path[1024];
	fz_context *c = fz_new_context(NULL, NULL, 0);
	soft_enabled = 1;
	core_draw();
	soft_enabled = 0;
	fb = soft_framebuffer(&w, &h);
	snprintf(path, sizeof path, "%s/%s", outdir, name);
	fz_try(c) {
		fz_pixmap *pix = fz_new_pixmap(c, fz_device_rgb(c), w, h, NULL, 0);
		unsigned char *d = fz_pixmap_samples(c, pix);
		int k;
		for (k = 0; k < w * h; k++) {
			d[k * 3 + 0] = fb[k * 4 + 2];
			d[k * 3 + 1] = fb[k * 4 + 1];
			d[k * 3 + 2] = fb[k * 4 + 0];
		}
		fz_save_pixmap_as_png(c, pix, path);
		fz_drop_pixmap(c, pix);
	}
	fz_catch(c) fprintf(stderr, "png: %s\n", fz_caught_message(c));
	fz_drop_context(c);
}

/* Fait tourner la boucle jusqu'à ce que la vue soit entièrement nette. */
static double pump(const char *label, double timeout)
{
	double t0 = platform_time(), t, tv = -1;
	int frames = 0;
	char st[256];
	for (;;) {
		core_poll();
		core_draw();
		frames++;
		if (tv < 0 && core_view_complete()) tv = (platform_time() - t0) * 1000;
		if (!core_busy()) break;
		wait_wake(0.02);
		if (platform_time() - t0 > timeout) { printf("  !! délai dépassé\n"); break; }
	}
	t = (platform_time() - t0) * 1000;
	core_stats(st, sizeof st);
	printf("%-40s net: %8.1f ms  repos: %8.1f ms  %s\n", label, tv, t, st);
	return tv;
}

/* mesure le coût d'une image pendant une interaction (sans attendre les rendus) */
static double frame_cost(void)
{
	double t0 = platform_time();
	core_poll();
	core_draw();
	return (platform_time() - t0) * 1000;
}

int main(int argc, char **argv)
{
	const char *file;
	int threads = 0, i, n;
	double t0, worst = 0;
	char name[64];
	if (argc < 2) { fprintf(stderr, "usage: harness fichier.pdf [dossier_sortie] [threads] [scenario]\n"); return 1; }
	file = argv[1];
	if (argc > 2) outdir = argv[2];
	if (argc > 3) threads = atoi(argv[3]);
	soft_enabled = 0;
	if (core_init(threads)) return 1;
	gfx_init();
	core_set_dpi(96);
	core_resize(W, H);

	printf("== %s\n", file);
	if (argc > 4 && !strcmp(argv[4], "stress")) {
		/* actions aléatoires enchaînées sans attendre la fin des rendus */
		unsigned seed = 12345;
		int nf = argc - 5, maxtabs = 0;
		core_open(file);
		for (i = 0; i < 4000; i++) {
			int a, x, y;
			seed = seed * 1103515245 + 12345; a = (seed >> 16) % (nf > 0 ? 26 : 16); if (nf <= 0 && (seed >> 8) % 5 == 0) a = 22 + (seed >> 20) % 4;
			seed = seed * 1103515245 + 12345; x = (seed >> 16) % W;
			seed = seed * 1103515245 + 12345; y = (seed >> 16) % H;
			switch (a) {
			case 0: case 1: case 2: core_wheel(1, 0, x, y, LMOD_CTRL); break;
			case 3: case 4: core_wheel(-1, 0, x, y, LMOD_CTRL); break;
			case 5: core_wheel(-2, 0, x, y, 0); break;
			case 6: core_mouse_down(BTN_LEFT, x, y, 0); core_mouse_move(x - 200, y - 90, 0); core_mouse_up(BTN_LEFT, x - 200, y - 90, 0); break;
			case 7: core_key(K_PGDN, 0); break;
			case 8: core_key(K_PGUP, 0); break;
			case 9: core_char('f'); break;
			case 10: core_char('l'); break;
			case 11: if (i % 7 == 0) core_char('r'); break;
			case 12: core_mouse_down(BTN_RIGHT, x, y, 0); core_mouse_up(BTN_RIGHT, x + 120, y + 80, 0); break;
			case 13: core_key(K_END, 0); break;
			case 14: if (i % 97 == 0) core_reload(); break;
			case 15: core_resize(W - (x % 400), H - (y % 300)); break;
			case 22: core_char('d'); break;
			case 23: if (i % 3 == 0) core_char('D'); break;
			case 24: core_char('c'); break;
			case 25: core_wheel(y & 1 ? 3 : -3, 0, x, y, 0); break;
			/* onglets */
			case 16: core_open(argv[5 + (x % nf)]); break;
			case 17: if (core_tab_count() > 1 || (i % 5 == 0)) core_key('W', LMOD_CTRL); break;
			case 18: core_key(K_TAB, LMOD_CTRL | ((y & 1) ? LMOD_SHIFT : 0)); break;
			case 19: core_mouse_move(x, 15, 0); core_mouse_down(BTN_LEFT, x, 15, 0); core_mouse_up(BTN_LEFT, x, 15, 0); break;
			case 20: core_key('T', LMOD_CTRL | LMOD_SHIFT); break;
			case 21: core_mouse_down(BTN_MIDDLE, x, 15, 0); core_mouse_up(BTN_MIDDLE, x, 15, 0); break;
			}
			/* onglet « Accueil » (Ctrl+T) de temps en temps : les clics suivants y ouvrent des fichiers récents */
			seed = seed * 1103515245 + 12345;
			if ((seed >> 16) % 37 == 0) core_key('T', LMOD_CTRL);
			/* recherche (Ctrl+F) mêlée au reste */
			seed = seed * 1103515245 + 12345;
			if ((seed >> 16) % 17 == 0) {
				static const char *words[] = { "H7", "lorem", "tol\xc3\xa9rance", "Page 3", "zz", "A-A", "e" };
				const char *w;
				switch ((seed >> 8) % 7) {
				case 0: core_key('F', LMOD_CTRL); for (w = words[(seed >> 20) % 7]; *w; w++) core_char((unsigned char)*w); break;
				case 1: core_key(K_ENTER, 0); break;
				case 2: core_key(K_ENTER, LMOD_SHIFT); break;
				case 3: core_key(K_F3, (seed >> 4) & 1 ? LMOD_SHIFT : 0); break;
				case 4: core_key(K_ESC, 0); break;
				case 5: core_key(K_BACKSPACE, 0); break;
				case 6: core_key(K_PGDN, 0); break;
				}
			}
			core_poll();
			core_draw();
			if (core_tab_count() > maxtabs) maxtabs = core_tab_count();
			if (i % 50 == 0) wait_wake(0.01);
		}
		core_resize(W, H);
		printf("onglets ouverts à la fin : %d (max %d)\n", core_tab_count(), maxtabs);
		pump("stress : retour au repos", 300);
		save("stress.png");
		core_shutdown();
		printf("stress OK, textures restantes : %ld octets\n", soft_tex_bytes);
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "modes")) {
		/* modes d'affichage : deux pages, page de garde, page par page */
		char st[256];
		core_open(file);
		pump("ouverture (une page, continu)", 120);
		core_char('f');
		pump("page entière", 120);
		save("m01_une_page.png");
		core_char('d');
		pump("deux pages, continu", 120);
		save("m02_deux_pages.png");
		core_key(K_PGDN, 0);
		pump("  page suivante (rangée 2)", 120);
		save("m03_deux_pages_rangee2.png");
		core_char('D');
		pump("page de garde séparée", 120);
		save("m04_garde_rangee.png");
		core_key(K_HOME, LMOD_CTRL);
		pump("  début : page de garde seule", 120);
		save("m05_garde_seule.png");
		core_char('c');
		pump("page par page (deux pages + garde)", 120);
		save("m06_page_par_page_garde.png");
		for (i = 0; i < 3; i++) {
			core_wheel(-1, 0, W / 2, H / 2, 0);
			snprintf(name, sizeof name, "  molette bas -> rangée suivante (%d)", i + 1);
			pump(name, 120);
		}
		save("m07_page_par_page_r4.png");
		core_stats(st, sizeof st); printf("  %s\n", st);
		core_wheel(1, 0, W / 2, H / 2, 0);
		pump("  molette haut -> rangée précédente", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		core_char('d');
		pump("une page, page par page", 120);
		save("m08_une_page_par_page.png");
		core_key(K_END, 0);
		pump("  dernière page", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		for (i = 0; i < 4; i++) core_wheel(1, 0, W / 2, H / 2, LMOD_CTRL);
		pump("  zoom x2,5", 120);
		for (i = 0; i < 40; i++) core_wheel(-1, 0, W / 2, H / 2, 0);
		pump("  défilement jusqu'en bas (reste sur la dernière)", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		for (i = 0; i < 60; i++) core_wheel(1, 0, W / 2, H / 2, 0);
		pump("  défilement vers le haut (pages précédentes)", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		save("m09_zoom_page_par_page.png");
		core_char('c');
		core_char('f');
		pump("retour : une page, continu", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		core_shutdown();
		printf("textures restantes : %ld octets\n", soft_tex_bytes);
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "liens")) {
		/* hyperliens : repérage au curseur, clic, retour (Alt+←), glisser depuis un lien */
		int bx[16], by[16], nb = 0, inband = 0, x, y, k;
		const char *fit = getenv("LIRE_FIT");   /* « l » : pleine largeur (destination précise dans la page) */
		core_open(file);
		pump("ouverture", 120);
		core_char(fit && fit[0] ? fit[0] : 'f');
		pump("ajustement", 120);
		for (y = 40; y < H && nb < 16; y += 3) {
			int hit = 0;
			for (x = 0; x < W && !hit; x += 10) {
				core_mouse_move(x, y, 0);
				if (core_cursor() == CUR_LINK) { hit = 1; if (!inband) { bx[nb] = x + 40; by[nb] = y; } }
			}
			if (hit && !inband) inband = 1;
			else if (!hit && inband) { by[nb] = (by[nb] + y) / 2; nb++; inband = 0; }
		}
		printf("liens trouvés : %d\n", nb);
		for (k = 0; k < nb; k++) {
			core_mouse_move(bx[k], by[k], 0);
			printf("lien %d en (%d,%d) : curseur %s\n", k, bx[k], by[k], core_cursor() == CUR_LINK ? "main (lien)" : "AUTRE");
			snprintf(name, sizeof name, "l%02d_survol.png", k);
			core_draw(); save(name);
			core_mouse_down(BTN_LEFT, bx[k], by[k], 0);
			core_mouse_up(BTN_LEFT, bx[k], by[k], 0);
			pump("clic", 120);
			printf("  -> page %d\n", core_current_page() + 1);
			snprintf(name, sizeof name, "l%02d_apres.png", k);
			save(name);
			core_key(K_LEFT, LMOD_ALT);
			pump("retour", 120);
			printf("  retour -> page %d\n", core_current_page() + 1);
		}
		if (nb > 0) {
			core_mouse_down(BTN_LEFT, bx[0], by[0], 0);
			core_mouse_move(bx[0] + 60, by[0] + 60, 0);
			core_mouse_up(BTN_LEFT, bx[0] + 60, by[0] + 60, 0);
			pump("glisser depuis un lien", 120);
			printf("glisser depuis un lien -> page %d (doit rester 1)\n", core_current_page() + 1);
		}
		core_shutdown();
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "proprietes")) {
		/* barres de défilement (survol, glissement) et panneau « Propriétés du document » */
		core_open(file);
		pump("ouverture", 120);
		core_char('l');
		pump("pleine largeur", 120);
		core_mouse_move(W / 2, H / 2, 0);
		save("p01_barre.png");
		core_mouse_move(W - 6, 34 + 600, 0);
		save("p02_survol_piste.png");
		core_mouse_move(W - 6, 34 + 10, 0);
		save("p03_survol_curseur.png");
		core_mouse_down(BTN_LEFT, W - 6, 34 + 10, 0);
		core_mouse_move(W - 6, 34 + 400, 0);
		pump("glissement du curseur", 120);
		save("p04_glissement.png");
		core_mouse_up(BTN_LEFT, W - 6, 34 + 400, 0);
		core_mouse_move(W - 6 - 34 * 4 + 17, 17, 0);   /* bouton « propriétés » (i) */
		save("p05a_bouton.png");
		core_mouse_down(BTN_LEFT, W - 6 - 34 * 4 + 17, 17, 0);
		core_mouse_up(BTN_LEFT, W - 6 - 34 * 4 + 17, 17, 0);
		core_mouse_move(W / 2, H / 2, 0);
		save("p05_proprietes.png");
		core_key('C', LMOD_CTRL);
		printf("--- presse-papiers ---\n%s--- fin ---\n", last_clipboard);
		core_wheel(-1, 0, W / 2, H / 2, 0);
		save("p06_proprietes_defile.png");
		core_resize(900, 520);
		core_key(K_HOME, 0);
		save("p07_proprietes_petite.png");
		core_key(K_END, 0);
		save("p08_proprietes_petite_fin.png");
		core_key(K_ESC, 0);
		save("p09_ferme.png");
		core_shutdown();
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "recherche")) {
		/* Ctrl+F : saisie incrémentale, comptage sur tout le document, Entrée / Maj+Entrée / F3, Échap */
		extern char paste_buf[256];
		const char *q1 = argc > 5 ? argv[5] : "tolerance", *q2 = argc > 6 ? argv[6] : "Page 317";
		int tot, rk, pend, pg, k;
		double worst_frame = 0, tf;
		const char *c;
		core_open(file);
		pump("ouverture", 120);
		core_key('F', LMOD_CTRL);
		t0 = platform_time();
		for (c = q1; *c; c++) {
			unsigned char ch = (unsigned char)*c;
			core_char(ch);
			tf = frame_cost(); if (tf > worst_frame) worst_frame = tf;
		}
		for (;;) {
			tf = frame_cost(); if (tf > worst_frame) worst_frame = tf;
			core_find_info(&tot, &rk, &pend, &pg);
			if (!pend) break;
			if (platform_time() - t0 > 120) { printf("!! recherche non terminée\n"); break; }
			wait_wake(0.02);
		}
		printf("[%s] : %d résultats, courant %d (page %d), cherché en %.0f ms, image la plus lente %.1f ms, page affichée %d\n",
			q1, tot, rk, pg + 1, (platform_time() - t0) * 1000, worst_frame, core_current_page() + 1);
		pump("  vue nette sur le 1er résultat", 120);
		save("f01_premier.png");
		for (k = 0; k < 3; k++) core_key(K_ENTER, 0);
		core_find_info(&tot, &rk, &pend, &pg);
		printf("  3 x Entrée : courant %d / %d (page %d), page affichée %d\n", rk, tot, pg + 1, core_current_page() + 1);
		core_key(K_ENTER, LMOD_SHIFT);
		core_find_info(&tot, &rk, &pend, &pg);
		printf("  Maj+Entrée : courant %d / %d (page %d)\n", rk, tot, pg + 1);
		core_key(K_F3, 0); core_key(K_F3, LMOD_SHIFT); core_key(K_F3, LMOD_SHIFT);
		core_find_info(&tot, &rk, &pend, &pg);
		printf("  F3, Maj+F3 x2 : courant %d / %d (page %d)\n", rk, tot, pg + 1);
		/* dernier résultat puis Entrée : retour au premier */
		for (k = 0; k < tot - rk; k++) core_key(K_ENTER, 0);
		core_find_info(&tot, &rk, &pend, &pg);
		printf("  jusqu'au dernier : courant %d / %d (page %d)\n", rk, tot, pg + 1);
		core_key(K_ENTER, 0);
		core_find_info(&tot, &rk, &pend, &pg);
		printf("  Entrée après le dernier : courant %d / %d (page %d)\n", rk, tot, pg + 1);
		pump("  vue nette", 120);
		save("f02_rebouclage.png");
		/* nouvelle recherche : Ctrl+F sélectionne le texte, la frappe le remplace */
		core_key('F', LMOD_CTRL);
		t0 = platform_time();
		for (c = q2; *c; c++) core_char((unsigned char)*c);
		for (;;) {
			core_poll(); core_draw();
			core_find_info(&tot, &rk, &pend, &pg);
			if (!pend && rk > 0) break;
			if (!pend && tot == 0) break;
			if (platform_time() - t0 > 120) break;
			wait_wake(0.02);
		}
		printf("[%s] : %d résultats, courant %d (page %d), %.0f ms, page affichée %d\n",
			q2, tot, rk, pg + 1, (platform_time() - t0) * 1000, core_current_page() + 1);
		pump("  vue nette", 120);
		save("f03_seconde.png");
		/* effacement, collage, recherche sans résultat */
		for (k = 0; k < 40; k++) core_key(K_BACKSPACE, 0);
		snprintf(paste_buf, sizeof paste_buf, "zzz introuvable\nligne 2");
		core_key('V', LMOD_CTRL);
		t0 = platform_time();
		do { core_poll(); core_draw(); core_find_info(&tot, &rk, &pend, &pg); wait_wake(0.02); }
		while (pend && platform_time() - t0 < 60);
		printf("collage [zzz introuvable] : %d résultats, %d pages en attente\n", tot, pend);
		save("f04_aucun.png");
		core_key(K_ESC, 0);
		core_find_info(&tot, &rk, &pend, &pg);
		printf("Échap : recherche fermée (%d résultats affichés)\n", tot);
		/* F3 barre fermée : rouvre et relance la dernière recherche */
		for (k = 0; k < 40; k++) core_key(K_BACKSPACE, 0);
		core_key('F', LMOD_CTRL);
		for (k = 0; k < 40; k++) core_key(K_BACKSPACE, 0);
		for (c = q1; *c; c++) core_char((unsigned char)*c);
		core_key(K_ESC, 0);
		core_key(K_F3, 0);
		t0 = platform_time();
		do { core_poll(); core_draw(); core_find_info(&tot, &rk, &pend, &pg); wait_wake(0.02); }
		while ((pend || rk == 0) && tot >= 0 && platform_time() - t0 < 60 && !(tot == 0 && !pend));
		printf("F3 barre fermée : %d résultats, courant %d (page %d)\n", tot, rk, pg + 1);
		/* changement de mode d'affichage pendant la recherche (barre ouverte : 'd' irait dans le champ) */
		core_key(K_ESC, 0);
		core_char('d');
		core_key(K_F3, 0);
		for (k = 0; k < 5; k++) core_key(K_ENTER, 0);
		pump("  deux pages + F3 + 5 x Entrée", 120);
		core_find_info(&tot, &rk, &pend, &pg);
		printf("  deux pages : courant %d / %d (page %d), page affichée %d\n", rk, tot, pg + 1, core_current_page() + 1);
		save("f05_deux_pages.png");
		/* rotation (barre ouverte : Ctrl+Maj++) : les surlignages suivent */
		core_key(K_PLUS, LMOD_CTRL | LMOD_SHIFT);
		core_key(K_ENTER, 0);
		pump("  rotation 90 + Entrée", 120);
		save("f07_rotation.png");
		core_key(K_MINUS, LMOD_CTRL | LMOD_SHIFT);
		/* boutons de la barre (souris) : survol, suivant x2, précédent, fermer */
		t0 = platform_time();
		do { core_poll(); core_draw(); core_find_info(&tot, &rk, &pend, &pg); wait_wake(0.02); }
		while (pend && platform_time() - t0 < 60);
		{
			int by = 34 + 8 + 16, bn = W - 12 - 16 - 50, bp = W - 12 - 16 - 85, bc = W - 12 - 16 - 15;
			core_find_info(&tot, &rk, &pend, &pg);
			printf("  avant les boutons : courant %d / %d\n", rk, tot);
			core_mouse_move(bn, by, 0);
			save("f06_survol_suivant.png");
			core_mouse_down(BTN_LEFT, bn, by, 0); core_mouse_up(BTN_LEFT, bn, by, 0);
			core_mouse_down(BTN_LEFT, bn, by, 0); core_mouse_up(BTN_LEFT, bn, by, 0);
			core_find_info(&tot, &rk, &pend, &pg);
			printf("  bouton suivant x2 : courant %d / %d\n", rk, tot);
			core_mouse_down(BTN_LEFT, bp, by, 0); core_mouse_up(BTN_LEFT, bp, by, 0);
			core_find_info(&tot, &rk, &pend, &pg);
			printf("  bouton précédent : courant %d / %d\n", rk, tot);
			core_mouse_down(BTN_LEFT, bc, by, 0); core_mouse_up(BTN_LEFT, bc, by, 0);
			printf("  bouton fermer : mode de saisie %d (0 attendu)\n", core_input_mode());
		}
		core_key(K_ESC, 0);
		core_char('d');
		core_shutdown();
		printf("textures restantes : %ld octets\n", soft_tex_bytes);
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "saisie")) {
		/* champ de recherche : ← → Début Fin, Maj (sélection), Ctrl (mots), Retour arrière / Suppr,
		   collage au curseur, Ctrl+A/C/X, souris (clic, Maj+clic, glisser, double-clic), texte long */
		extern char paste_buf[256];
		extern char last_clipboard[4096];
		int cur, anc, tot, rk, pend, pg, k, p0, by = 34 + 8 + 16, fx0 = -1, fx1 = -1, x, fails = 0;
		const char *q, *c;
#define CHECK(cond, ...) do { int ok_; q = core_find_text(&cur, &anc); ok_ = (cond); if (!ok_) fails++; \
		printf("  %s ", ok_ ? "ok  " : "ÉCHEC"); printf(__VA_ARGS__); printf("   [%s] curseur %d, sélection %d\n", q, cur, anc); } while (0)
#define TYPE(s) for (c = (s); *c; c++) core_char((unsigned char)*c)
#define WAIT_FIND() do { t0 = platform_time(); do { core_poll(); core_draw(); core_find_info(&tot, &rk, &pend, &pg); wait_wake(0.02); } \
		while (pend && platform_time() - t0 < 60); } while (0)
		core_open(file);
		pump("ouverture", 120);
		core_key(K_PGDN, 0); core_key(K_PGDN, 0);
		pump("page 3", 120);
		core_key('F', LMOD_CTRL);
		TYPE("tolerence");
		WAIT_FIND();
		p0 = core_current_page();
		printf("[tolerence] (faute de frappe) : %d résultats, page affichée %d\n", tot, p0 + 1);
		/* le cas signalé : ← pour corriger le mot ne doit plus faire défiler le document */
		for (k = 0; k < 3; k++) core_key(K_LEFT, 0);
		CHECK(cur == 6 && core_current_page() == p0, "3 x ← : curseur avant « nce », page affichée %d (avant : %d)", core_current_page() + 1, p0 + 1);
		core_key(K_BACKSPACE, 0);
		core_char('a');
		CHECK(!strcmp(q, "tolerance") && cur == 6, "Retour arrière + « a » : mot corrigé");
		WAIT_FIND();
		CHECK(tot > 0, "recherche relancée : %d résultats, courant %d (page %d)", tot, rk, pg + 1);
		pump("  vue nette", 120);
		save("g01_curseur_milieu.png");
		core_key(K_RIGHT, 0);
		CHECK(cur == 7, "→ : un caractère à droite");
		core_key(K_HOME, 0);
		CHECK(cur == 0 && anc == 0, "Début");
		core_key(K_END, LMOD_SHIFT);
		CHECK(cur == 9 && anc == 0, "Maj+Fin : tout sélectionné");
		save("g02_selection.png");
		core_key(K_LEFT, 0);
		CHECK(cur == 0 && anc == 0, "← avec sélection : curseur au début de la sélection");
		core_key(K_RIGHT, LMOD_SHIFT); core_key(K_RIGHT, LMOD_SHIFT);
		TYPE("TA");
		CHECK(!strcmp(q, "TAlerance") && cur == 2, "Maj+→ x2 puis frappe : la sélection est remplacée");
		/* caractères accentués (2 octets) et mots */
		core_key('A', LMOD_CTRL);
		CHECK(cur == 9 && anc == 0, "Ctrl+A : tout le champ sélectionné");
		core_char('p'); core_char('i'); core_char(0xe8); TYPE("ce usinage");
		CHECK(!strcmp(q, "pi\xc3\xa8""ce usinage") && cur == 14, "frappe sur la sélection : remplacée");
		core_key(K_LEFT, LMOD_CTRL);
		CHECK(cur == 7, "Ctrl+← : début du mot « usinage »");
		core_key(K_LEFT, LMOD_CTRL);
		CHECK(cur == 0, "Ctrl+← : début du mot « pièce »");
		core_key(K_RIGHT, LMOD_CTRL);
		CHECK(cur == 7, "Ctrl+→ : début du mot suivant");
		core_key(K_LEFT, LMOD_CTRL | LMOD_SHIFT);
		CHECK(cur == 0 && anc == 7, "Ctrl+Maj+← : mot sélectionné");
		core_key(K_HOME, 0); core_key(K_RIGHT, 0); core_key(K_RIGHT, 0);
		CHECK(cur == 2, "Début, → x2");
		core_key(K_RIGHT, 0);
		CHECK(cur == 4, "→ sur « è » : saute ses 2 octets");
		core_key(K_DELETE, 0);
		CHECK(!strcmp(q, "pi\xc3\xa8""e usinage") && cur == 4, "Suppr : efface le caractère après le curseur");
		core_key(K_BACKSPACE, 0);
		CHECK(!strcmp(q, "pie usinage") && cur == 2, "Retour arrière : efface « è » entier");
		core_key(K_END, 0);
		core_key(K_BACKSPACE, LMOD_CTRL);
		CHECK(!strcmp(q, "pie ") && cur == 4, "Ctrl+Retour arrière : efface le mot");
		core_key(K_HOME, 0);
		core_key(K_DELETE, LMOD_CTRL);
		CHECK(!q[0] && cur == 0, "Ctrl+Suppr : efface le mot suivant, champ vide");
		core_find_info(&tot, &rk, &pend, &pg);
		CHECK(tot == 0, "champ vide : plus de résultats affichés");
		/* collage au curseur, copier / couper */
		TYPE("abc");
		core_key(K_LEFT, 0);
		snprintf(paste_buf, sizeof paste_buf, "XY\nligne 2");
		core_key('V', LMOD_CTRL);
		CHECK(!strcmp(q, "abXYc") && cur == 4, "Ctrl+V au curseur (première ligne seulement)");
		core_key(K_LEFT, LMOD_SHIFT); core_key(K_LEFT, LMOD_SHIFT);
		last_clipboard[0] = 0;
		core_key('C', LMOD_CTRL);
		CHECK(!strcmp(last_clipboard, "XY"), "Ctrl+C : sélection du champ copiée [%s]", last_clipboard);
		core_key('X', LMOD_CTRL);
		CHECK(!strcmp(q, "abc") && cur == 2 && !strcmp(last_clipboard, "XY"), "Ctrl+X : sélection coupée");
		/* navigation dans le document toujours possible barre ouverte */
		p0 = core_current_page();
		core_key(K_PGDN, 0);
		pump("  Page suiv. barre ouverte", 120);
		CHECK(core_current_page() == p0 + 1 && cur == 2, "Page suiv. : le document défile (%d -> %d), le champ ne bouge pas", p0 + 1, core_current_page() + 1);
		core_key(K_DOWN, 0);
		CHECK(core_input_mode() == INPUT_FIND, "↓ : défilement, barre toujours ouverte");
		/* souris : repérage du champ par le curseur texte */
		core_key('A', LMOD_CTRL);
		TYPE("lorem ipsum dolor");
		save("g03_avant_clic.png");
		for (x = W / 3; x < W; x++) {
			core_mouse_move(x, by, 0);
			if (core_cursor() == CUR_TEXT) { if (fx0 < 0) fx0 = x; fx1 = x; }
		}
		CHECK(fx0 > 0 && fx1 > fx0 + 50, "champ repéré à la souris : x de %d à %d (curseur texte)", fx0, fx1);
		core_mouse_down(BTN_LEFT, fx0 + 2, by, 0); core_mouse_up(BTN_LEFT, fx0 + 2, by, 0);
		CHECK(cur == 0 && anc == 0, "clic au bord gauche du champ : curseur au début");
		core_mouse_down(BTN_LEFT, fx1 - 2, by, LMOD_SHIFT); core_mouse_up(BTN_LEFT, fx1 - 2, by, LMOD_SHIFT);
		CHECK(cur == 17 && anc == 0, "Maj+clic au bout : sélection jusqu'à la fin");
		core_mouse_down(BTN_LEFT, fx0 + 60, by, 0);
		k = core_find_text(&cur, &anc) ? cur : -1;
		core_mouse_move(fx0 + 2, by, 0);
		core_mouse_up(BTN_LEFT, fx0 + 2, by, 0);
		CHECK(cur == 0 && anc == k && k > 5 && k < 17, "glisser de x+60 vers le début : sélection 0..%d", k);
		core_mouse_down(BTN_LEFT, fx0 + 10, by, 0); core_mouse_up(BTN_LEFT, fx0 + 10, by, 0);
		core_mouse_double(BTN_LEFT, fx0 + 10, by, 0); core_mouse_up(BTN_LEFT, fx0 + 10, by, 0);
		CHECK(anc == 0 && cur == 5, "double-clic : mot « lorem » sélectionné");
		save("g04_double_clic.png");
		/* texte plus long que le champ : la partie montrée suit le curseur */
		core_key(K_END, 0);
		TYPE(" sit amet consectetur adipiscing elit sed do eiusmod tempor");
		save("g05_long_fin.png");
		core_key(K_HOME, 0);
		save("g06_long_debut.png");
		for (k = 0; k < 8; k++) core_key(K_RIGHT, LMOD_CTRL);
		save("g07_long_milieu.png");
		CHECK(core_input_mode() == INPUT_FIND, "texte long, Ctrl+→ x8");
		/* Ctrl+F rouvre avec le texte sélectionné ; Entrée annule la sélection */
		core_key(K_ESC, 0);
		core_key('F', LMOD_CTRL);
		k = (int)strlen(core_find_text(&cur, &anc));
		CHECK(cur == k && anc == 0, "Ctrl+F : texte gardé, tout sélectionné");
		core_key(K_ENTER, 0);
		CHECK(cur == k && anc == k, "Entrée : sélection annulée, curseur à la fin");
		core_key(K_ESC, 0);
		core_shutdown();
		printf("%s : %d échec(s)\n", fails ? "ÉCHEC" : "OK", fails);
		return fails != 0;
#undef CHECK
#undef TYPE
#undef WAIT_FIND
	}
	if (argc > 4 && !strcmp(argv[4], "texte")) {
		/* sélection de texte : survol (curseur texte), glisser, double-clic, Ctrl+C, Ctrl+A, clic dans le vide */
		extern char last_clipboard[4096];
		int x = -1, y = -1, gx, gy, ex = -1, ey = -1;
		core_open(file);
		pump("ouverture", 120);
		for (gy = 120; gy < H - 60 && x < 0; gy += 7)
			for (gx = 120; gx < W - 200 && x < 0; gx += 9) {
				core_mouse_move(gx, gy, 0);
				if (core_cursor() == CUR_TEXT) { x = gx; y = gy; }
			}
		for (gy = 60; gy < H - 60 && ex < 0; gy += 11) {
			core_mouse_move(W / 2, gy, 0);
			if (core_cursor() == CUR_ARROW) { ex = W / 2; ey = gy; }
		}
		printf("texte trouvé sous le curseur en (%d,%d), zone vide en (%d,%d)\n", x, y, ex, ey);
		if (x < 0) { core_shutdown(); return 1; }
		core_mouse_down(BTN_LEFT, x, y, 0);
		printf("curseur pendant la sélection : %s\n", core_cursor() == CUR_TEXT ? "texte" : "AUTRE");
		for (i = 1; i <= 10; i++) core_mouse_move(x + i * 40, y + i * 30, 0);
		core_mouse_up(BTN_LEFT, x + 400, y + 300, 0);
		core_draw();
		save("x01_selection.png");
		core_key('C', LMOD_CTRL);
		printf("Ctrl+C après glisser : [%.200s]\n", last_clipboard);
		last_clipboard[0] = 0;
		if (!core_mouse_double(BTN_LEFT, x + 2, y, 0)) printf("!! double-clic non traité\n");
		core_mouse_up(BTN_LEFT, x + 2, y, 0);
		core_key('C', LMOD_CTRL);
		printf("double-clic + Ctrl+C : [%s]\n", last_clipboard);
		save("x02_mot.png");
		if (ex >= 0) {
			double before;
			char st[256];
			core_mouse_down(BTN_LEFT, ex, ey, 0);
			printf("clic dans le vide : curseur %s\n", core_cursor() == CUR_HAND ? "main (déplacement)" : "AUTRE");
			core_mouse_move(ex, ey - 120, 0);
			core_mouse_up(BTN_LEFT, ex, ey - 120, 0);
			last_clipboard[0] = 0;
			core_key('C', LMOD_CTRL);
			printf("après clic dans le vide, Ctrl+C : [%s] (vide attendu)\n", last_clipboard);
			(void)before; (void)st;
		}
		core_key('A', LMOD_CTRL);
		core_key('C', LMOD_CTRL);
		printf("Ctrl+A + Ctrl+C : %d octets, début [%.120s]\n", (int)strlen(last_clipboard), last_clipboard);
		core_draw();
		save("x03_tout.png");
		core_key(K_ESC, 0);
		/* page tournée de 90° : la sélection doit suivre */
		core_char('r');
		pump("rotation 90", 120);
		x = -1;
		for (gy = 120; gy < H - 60 && x < 0; gy += 7)
			for (gx = 120; gx < W - 200 && x < 0; gx += 9) {
				core_mouse_move(gx, gy, 0);
				if (core_cursor() == CUR_TEXT) { x = gx; y = gy; }
			}
		if (x >= 0) {
			core_mouse_down(BTN_LEFT, x, y, 0);
			for (i = 1; i <= 10; i++) core_mouse_move(x - i * 25, y + i * 25, 0);
			core_mouse_up(BTN_LEFT, x - 250, y + 250, 0);
			last_clipboard[0] = 0;
			core_key('C', LMOD_CTRL);
			printf("rotation 90 : texte en (%d,%d), Ctrl+C : [%.160s]\n", x, y, last_clipboard);
			core_draw();
			save("x04_rotation.png");
		} else printf("!! rotation 90 : pas de texte trouvé\n");
		core_shutdown();
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "onglet_accueil")) {
		/* bouton + / Ctrl+T : onglet « Accueil » ; un fichier ouvert depuis cet onglet prend sa place */
		const char *A = argv[5], *B = argv[6];
		int x, y, k, vis;
		char st[300];
#define ETAT(msg) do { vis = core_home_card_center(0, &x, &y); printf("%-58s onglets=%d actif=%d accueil=%s  [%s]\n", msg, core_tab_count(), core_active_tab(), vis ? "oui" : "non", core_home_path(0) ? core_home_path(0) : "-"); } while (0)
		core_open(B); pump("  B", 120);
		core_open(A); pump("  A", 120);
		while (core_tab_count()) core_key('W', LMOD_CTRL);
		core_open(A); pump("  A", 120);
		ETAT("A ouvert");
		core_key('T', LMOD_CTRL);
		for (k = 0; k < 3; k++) { core_poll(); core_draw(); }
		ETAT("Ctrl+T : onglet Accueil (attendu 2 onglets, actif 1)");
		save("t01_onglet_accueil.png");
		core_key('T', LMOD_CTRL);
		ETAT("Ctrl+T encore : pas de 2e onglet Accueil (attendu 2)");
		/* carte 1 = B (A en tête) : B remplace l'onglet Accueil */
		if (core_home_card_center(1, &x, &y)) { core_mouse_down(BTN_LEFT, x, y, 0); core_mouse_up(BTN_LEFT, x, y, 0); }
		pump("  clic sur B", 120);
		ETAT("clic sur B : B à la place de l'Accueil (attendu 2, actif 1)");
		core_stats(st, sizeof st); printf("    %.60s\n", st);
		save("t02_b_remplace.png");
		/* Accueil puis A, déjà ouvert dans l'onglet 0 : l'Accueil se referme, A s'active */
		core_key('T', LMOD_CTRL);
		ETAT("Ctrl+T (attendu 3, actif 2)");
		k = -1;
		for (x = 0; x < core_home_count(); x++) if (!strcmp(core_home_path(x), A)) k = x;
		if (core_home_card_center(k, &x, &y)) { core_mouse_down(BTN_LEFT, x, y, 0); core_mouse_up(BTN_LEFT, x, y, 0); }
		ETAT("clic sur A déjà ouvert (attendu 2, actif 0)");
		/* échec d'ouverture depuis l'Accueil : on y reste */
		core_key('T', LMOD_CTRL);
		core_open("testpdf/faux.pdf");
		for (k = 0; k < 3; k++) { core_poll(); core_draw(); }
		ETAT("fichier illisible depuis l'Accueil (attendu 3, actif 2, accueil)");
		core_key('W', LMOD_CTRL);
		ETAT("Ctrl+W sur l'Accueil (attendu 2)");
		/* plus aucun onglet, puis bouton + : clic dans la barre */
		while (core_tab_count()) core_key('W', LMOD_CTRL);
		ETAT("tout fermé (attendu 0 onglet, accueil)");
		for (x = 4; x < 120; x += 2) {
			core_mouse_move(x, 17, 0);
			core_mouse_down(BTN_LEFT, x, 17, 0); core_mouse_up(BTN_LEFT, x, 17, 0);
			if (core_tab_count()) break;
		}
		ETAT("clic sur + (attendu 1 onglet Accueil)");
		save("t03_plus.png");
		if (core_home_card_center(0, &x, &y)) { core_mouse_down(BTN_LEFT, x, y, 0); core_mouse_up(BTN_LEFT, x, y, 0); }
		pump("  clic sur la 1re carte", 120);
		ETAT("ouvert depuis l'onglet Accueil (attendu 1 onglet, document)");
		core_key(K_F1, 0);
		save("t04_aide.png");
		core_key(K_ESC, 0);
		core_shutdown();
		printf("textures restantes : %ld octets\n", soft_tex_bytes);
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "accueil")) {
		/* page d'accueil : historique, miniatures, clic, ×, menu, clavier, fichier disparu ou modifié, limite */
		extern char last_clipboard[4096];
		extern int ctx_menu_answer;
		const char *dd = platform_data_dir();
		char tmp[1200], tf[1200], big[1200];
		int nf = argc - 5, k, x, y, tw, th, tw2, th2, cnt;
		long long sz, mt, sz1 = 0, mt1;
		printf("dossier de données : %s, historique au démarrage : %d fichier(s)\n", dd, core_home_count());
		for (k = 0; k < 4; k++) { core_poll(); core_draw(); wait_wake(0.02); }
		save("h00_accueil.png");
		/* ouverture de chaque fichier, attente de sa miniature */
		for (k = 0; k < nf; k++) {
			core_open(argv[5 + k]);
			pump("  ouverture", 120);
			t0 = platform_time();
			while (!core_home_thumb(0, &tw, &th) && platform_time() - t0 < 60) { core_poll(); core_draw(); wait_wake(0.02); }
			printf("  %-40s miniature %dx%d en %.0f ms (après vue nette)\n", argv[5 + k], tw, th, (platform_time() - t0) * 1000);
		}
		while (core_tab_count()) core_key('W', LMOD_CTRL);
		for (k = 0; k < 8; k++) { core_poll(); core_draw(); wait_wake(0.01); }
		printf("tous les onglets fermés : %d entrées, la première : %s\n", core_home_count(), core_home_path(0));
		save("h01_recents.png");
		/* survol de la carte 1 : bouton × et infobulle du chemin */
		if (core_home_card_center(1, &x, &y)) {
			core_mouse_move(x, y, 0);
			t0 = platform_time(); while (platform_time() - t0 < 0.7) { core_poll(); core_draw(); wait_wake(0.05); }
			save("h02_survol.png");
		}
		/* clic sur la carte 2 : ouverture, puis elle passe en tête */
		snprintf(big, sizeof big, "%s", core_home_path(2) ? core_home_path(2) : "");
		if (core_home_card_center(2, &x, &y)) {
			core_mouse_down(BTN_LEFT, x, y, 0); core_mouse_up(BTN_LEFT, x, y, 0);
			pump("  clic sur la 3e carte", 120);
			printf("  onglets : %d, en tête de l'historique : %s (attendu %s)\n", core_tab_count(), core_home_path(0), big);
			core_key('W', LMOD_CTRL);
		}
		/* bouton × de la carte 0 : retirée, miniature effacée */
		cnt = core_home_count();
		snprintf(big, sizeof big, "%s", core_home_path(0));
		if (core_home_card_center(0, &x, &y)) {
			int rx = x - 112 + 224 - 30 + 13, ry = y - 79 + 4 + 13;
			core_mouse_move(rx, ry, 0);
			core_draw();
			save("h03_survol_croix.png");
			core_mouse_down(BTN_LEFT, rx, ry, 0); core_mouse_up(BTN_LEFT, rx, ry, 0);
			printf("  × : %d -> %d entrées, « %s » encore présent : %s\n", cnt, core_home_count(), big,
				core_home_path(0) && !strcmp(core_home_path(0), big) ? "OUI (!!)" : "non");
		}
		/* menu contextuel : copier le chemin, puis retirer */
		if (core_home_card_center(0, &x, &y)) {
			ctx_menu_answer = 2;
			core_mouse_down(BTN_RIGHT, x, y, 0); core_mouse_up(BTN_RIGHT, x, y, 0);
			printf("  menu « copier le chemin » : presse-papiers = %s\n", last_clipboard);
			cnt = core_home_count();
			ctx_menu_answer = 4;
			core_mouse_down(BTN_RIGHT, x, y, 0); core_mouse_up(BTN_RIGHT, x, y, 0);
			printf("  menu « retirer » : %d -> %d entrées\n", cnt, core_home_count());
		}
		/* clavier : flèche droite x2 puis Entrée = 2e carte */
		snprintf(big, sizeof big, "%s", core_home_path(1) ? core_home_path(1) : "");
		core_key(K_RIGHT, 0); core_draw(); save("h04_clavier.png");
		core_key(K_RIGHT, 0); core_key(K_ENTER, 0);
		pump("  clavier : Entrée", 120);
		printf("  clavier : onglets %d, ouvert %s (attendu %s)\n", core_tab_count(), core_home_path(0), big);
		core_key('W', LMOD_CTRL);
		/* fichier modifié (nouvel export) : miniature refaite ; puis fichier disparu */
		if (nf >= 2) {
			snprintf(tmp, sizeof tmp, "%s/plan copie é.pdf", dd);
			for (k = 0; k < 2; k++) {
				char cmd[3000];
				snprintf(cmd, sizeof cmd, "cp '%s' '%s'", argv[5 + k], tmp);
				if (system(cmd)) printf("!! copie\n");
				if (k) { struct timespec ts = { 1, 100000000 }; nanosleep(&ts, NULL); if (system("true")) {} snprintf(cmd, sizeof cmd, "touch '%s'", tmp); if (system(cmd)) {} }
				core_open(tmp);
				pump("  ouverture copie", 120);
				t0 = platform_time();
				while (platform_time() - t0 < 60) {
					core_poll(); core_draw(); wait_wake(0.02);
					if (core_home_thumb(0, &tw2, &th2) && (k == 0 || tw2 != tw || th2 != th)) break;
				}
				thumb_path_for_test(tmp, tf, sizeof tf);
				platform_file_info(tf, &sz, &mt);
				printf("  copie, version %d : miniature %dx%d, PNG %lld octets\n", k + 1, tw2, th2, sz);
				if (k == 0) { tw = tw2; th = th2; sz1 = sz; mt1 = mt; (void)mt1; }
				core_key('W', LMOD_CTRL);
			}
			printf("  miniature refaite après modification du fichier : %s\n", (tw2 != tw || th2 != th || sz != sz1) ? "oui" : "NON (!!)");
			unlink(tmp);
			for (k = 0; k < 4; k++) { core_poll(); core_draw(); }
			if (core_home_card_center(0, &x, &y)) {
				core_mouse_down(BTN_LEFT, x, y, 0); core_mouse_up(BTN_LEFT, x, y, 0);
				core_draw();
				printf("  clic sur un fichier disparu : onglets %d (0 attendu)\n", core_tab_count());
				save("h05_disparu.png");
			}
		}
		/* limite de l'historique : 45 fichiers ouverts */
		{
			char many[1200], cmd[3000];
			int nthumbs = 0;
			snprintf(many, sizeof many, "%s/nombreux", dd);
			mkdir(many, 0755);
			for (k = 0; k < 45; k++) {
				snprintf(tmp, sizeof tmp, "%s/fichier %02d.pdf", many, k);
				snprintf(cmd, sizeof cmd, "cp '%s' '%s'", argv[5], tmp);
				if (system(cmd)) printf("!! copie\n");
				core_open(tmp);
				for (n = 0; n < 3; n++) { core_poll(); core_draw(); wait_wake(0.01); }
				core_key('W', LMOD_CTRL);
			}
			t0 = platform_time();
			while (platform_time() - t0 < 3) { core_poll(); core_draw(); wait_wake(0.02); }
			snprintf(cmd, sizeof cmd, "ls '%s/miniatures' | grep -c png", dd);
			{
				FILE *pp = popen(cmd, "r");
				if (pp) { if (fscanf(pp, "%d", &nthumbs) != 1) nthumbs = -1; pclose(pp); }
			}
			printf("  après 45 ouvertures : %d entrées (max 40), %d miniatures sur disque\n", core_home_count(), nthumbs);
		}
		for (k = 0; k < 20; k++) { core_poll(); core_draw(); wait_wake(0.01); }
		save("h06_beaucoup.png");
		core_wheel(-6, 0, W / 2, H / 2, 0);
		for (k = 0; k < 20; k++) { core_poll(); core_draw(); wait_wake(0.01); }
		save("h07_defile.png");
		core_resize(520, 700);
		for (k = 0; k < 20; k++) { core_poll(); core_draw(); wait_wake(0.01); }
		save("h08_etroit.png");
		core_resize(W, H);
		core_shutdown();
		printf("textures restantes : %ld octets\n", soft_tex_bytes);
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "memoire")) {
		/* mémoire pendant un déplacement rapide, très zoomé (le cas qui fait grimper la RAM) */
		int crans = argc > 5 ? atoi(argv[5]) : 12, f;
		long peak = 0, r;
		double worstf = 0, sumf = 0, incomplete = 0;
		char st[256];
		core_open(file);
		pump("ouverture", 120);
		if (core_page_count() > 1) { core_key(K_PGDN, 0); pump("page 2", 120); }
		printf("RSS au repos, page entière : %ld Mo\n", rss_mb());
		for (i = 0; i < crans; i++) core_wheel(1, 0, W / 2, H / 2, LMOD_CTRL);
		pump("zoom fort", 120);
		printf("RSS après zoom et anticipation : %ld Mo\n", rss_mb());
		/* balayage à vitesse constante (indépendante de la cadence d'images) : 6 s, 120 crans de molette par seconde */
		{
			double last, now, tinc = 0, dur = 6.0;
			t0 = last = platform_time();
			for (f = 0; (now = platform_time()) - t0 < dur; f++) {
				double tf, dt = now - last, n = 120 * dt;
				int phase = (int)(now - t0) % 4;
				last = now;
				if (phase == 0) core_wheel(0, (float)-n, W / 2, H / 2, 0);
				else if (phase == 2) core_wheel(0, (float)n, W / 2, H / 2, 0);
				else core_wheel((float)-n, 0, W / 2, H / 2, 0);
				tf = frame_cost();
				if (tf > worstf) worstf = tf;
				sumf += tf;
				if (!core_view_complete()) tinc += dt;
				r = rss_mb(); if (r > peak) peak = r;
				wait_wake(0.016);
			}
			incomplete = tinc / dur * 100;
			printf("balayage rapide (%d images en %.0f s) : RSS max %ld Mo, image moy. %.2f ms, pire %.1f ms, vue incomplète %.0f %% du temps\n",
				f, dur, peak, sumf / f, worstf, incomplete);
		}
		pump("retour au repos", 120);
		core_stats(st, sizeof st);
		printf("RSS final : %ld Mo — %s\n", rss_mb(), st);
		core_shutdown();
		printf("textures restantes : %ld octets\n", soft_tex_bytes);
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "auto")) {
		/* défilement automatique au clic molette : la vue file vers le curseur, s'arrête au relâchement */
		core_open(file);
		pump("ouverture", 120);
		for (i = 0; i < 4; i++) core_wheel(1, 0, W / 2, H / 2, LMOD_CTRL);
		pump("zoom", 120);
		save("a00_avant.png");
		core_mouse_down(BTN_MIDDLE, 800, 500 + 34, 0);
		core_mouse_move(805, 503 + 34, 0);   /* dans la zone morte : rien ne bouge */
		t0 = platform_time();
		while (platform_time() - t0 < 0.3) { core_poll(); core_draw(); wait_wake(0.016); }
		printf("zone morte : vue_complete=%d\n", core_view_complete());
		core_mouse_move(800, 700 + 34, 0);   /* 200 px vers le bas */
		t0 = platform_time();
		while (platform_time() - t0 < 1.0) { core_poll(); core_draw(); wait_wake(0.016); }
		save("a01_autoscroll.png");
		core_mouse_up(BTN_MIDDLE, 800, 700 + 34, 0);
		pump("relâché : arrêt et vue nette", 120);
		save("a02_arret.png");
		core_shutdown();
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "quitter")) {
		/* durée de l'arrêt (core_quick_exit) en plein travail de fond */
		int k;
		for (k = 0; k < 5; k++) {
			double tq;
			core_open(file);
			for (i = 0; i < 3 + k; i++) { core_poll(); core_draw(); wait_wake(0.05); }
			for (i = 0; i < 4; i++) core_wheel(1, 0, W / 2, H / 2, LMOD_CTRL);
			t0 = platform_time();
			while (platform_time() - t0 < 0.2 + 0.1 * k) { core_poll(); core_draw(); wait_wake(0.02); }
			tq = platform_time();
			core_quick_exit();
			printf("arrêt en plein travail : %.1f ms\n", (platform_time() - tq) * 1000);
			core_key('W', LMOD_CTRL);
		}
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "interactif")) {
		/* Ce que l'utilisateur ressent : après chaque action (en laissant le temps
		   d'anticiper entre deux actions, comme un humain), délai avant que la vue
		   soit entièrement nette. harness f sortie threads interactif [page] */
		int pg = argc > 5 ? atoi(argv[5]) : 1;
		double tot = 0;
		t0 = platform_time();
		core_open(file);
		if (pg > 1) { char b[16]; snprintf(b, sizeof b, "%d", pg); for (i = 0; b[i]; i++) core_char(b[i]); core_key(K_ENTER, 0); }
		tot += pump("ouverture -> page nette", 120);
		save("i01_ouverture.png");
		pump("  (anticipation)", 300);
		core_wheel(1, 0, W * 2 / 3, H / 3, LMOD_CTRL);
		tot += pump("molette +1 cran", 120);
		pump("  (anticipation)", 300);
		core_wheel(1, 0, W * 2 / 3, H / 3, LMOD_CTRL);
		tot += pump("molette +1 cran", 120);
		pump("  (anticipation)", 300);
		core_wheel(1, 0, W / 3, H / 2, LMOD_CTRL);
		tot += pump("molette +1 cran (autre endroit)", 120);
		save("i02_zoom.png");
		pump("  (anticipation)", 300);
		core_wheel(-1, 0, W / 2, H / 2, LMOD_CTRL);
		tot += pump("molette -1 cran", 120);
		pump("  (anticipation)", 300);
		core_mouse_down(BTN_LEFT, 1200, 700, 0);
		for (i = 1; i <= 20; i++) core_mouse_move(1200 - i * 40, 700 - i * 20, 0);
		core_mouse_up(BTN_LEFT, 400, 300, 0);
		tot += pump("glisser 800 x 400 px", 120);
		pump("  (anticipation)", 300);
		core_key(K_PGDN, 0);
		tot += pump("page suivante", 120);
		pump("  (anticipation)", 300);
		for (i = 0; i < 3; i++) core_wheel(1, 0, W / 2, H / 2, LMOD_CTRL);
		tot += pump("molette +3 crans d'un coup", 120);
		pump("  (anticipation)", 300);
		core_char('f');
		tot += pump("retour page entière", 120);
		printf("TOTAL des attentes ressenties : %.0f ms\n", tot);
		core_shutdown();
		return 0;
	}
	if (argc > 4 && !strcmp(argv[4], "tabs")) {
		/* scénario onglets : harness f1 sortie threads tabs f2 f3 ... */
		char st[256];
		int k, bw = 34, cwx = W - 6 - bw / 2, ccwx = W - 6 - bw - bw / 2;
		t0 = platform_time();
		core_open(file);
		pump("onglet 1 : premier affichage", 120);
		for (k = 5; k < argc; k++) {
			core_open(argv[k]);
			snprintf(name, sizeof name, "onglet %d : premier affichage", core_tab_count());
			pump(name, 120);
		}
		save("t01_onglets.png");
		/* zoom dans l'onglet actif, puis aller-retour */
		for (i = 0; i < 6; i++) core_wheel(1, 0, W / 2, H / 2, LMOD_CTRL);
		pump("dernier onglet : zoom x4", 120);
		printf("  zoom avant aller-retour : %.1f %%\n", core_zoom_percent());
		core_key(K_TAB, LMOD_CTRL);
		pump("Ctrl+Tab -> onglet 1 (retour)", 60);
		core_key(K_TAB, LMOD_CTRL | LMOD_SHIFT);
		pump("Ctrl+Maj+Tab -> dernier (retour)", 60);
		printf("  zoom après aller-retour : %.1f %%\n", core_zoom_percent());
		/* boutons de rotation de la barre */
		core_mouse_move(cwx, 17, 0);
		core_mouse_down(BTN_LEFT, cwx, 17, 0); core_mouse_up(BTN_LEFT, cwx, 17, 0);
		pump("bouton rotation horaire", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		save("t02_rotation_horaire.png");
		core_mouse_move(ccwx, 17, 0);
		core_mouse_down(BTN_LEFT, ccwx, 17, 0); core_mouse_up(BTN_LEFT, ccwx, 17, 0);
		core_mouse_down(BTN_LEFT, ccwx, 17, 0); core_mouse_up(BTN_LEFT, ccwx, 17, 0);
		pump("2 x bouton rotation antihoraire", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		/* infobulle */
		core_mouse_move(cwx, 16, 0);
		core_mouse_move(cwx, 17, 0);
		{ double tw = platform_time(); while (platform_time() - tw < 0.6) { core_poll(); core_draw(); wait_wake(0.05); } }
		save("t03_infobulle.png");
		core_mouse_leave();
		/* fermeture / réouverture */
		core_key('W', LMOD_CTRL);
		pump("Ctrl+W (fermer l'onglet)", 60);
		core_stats(st, sizeof st); printf("  %s\n", st);
		core_key('T', LMOD_CTRL | LMOD_SHIFT);
		pump("Ctrl+Maj+T (rouvrir)", 120);
		core_stats(st, sizeof st); printf("  %s\n", st);
		/* ouvrir un fichier déjà ouvert -> active l'onglet existant */
		core_open(file);
		printf("  réouverture du 1er fichier : onglet actif %d / %d\n", core_active_tab() + 1, core_tab_count());
		/* clic sur un onglet */
		core_mouse_down(BTN_LEFT, 6 + 100, 20, 0); core_mouse_up(BTN_LEFT, 6 + 100, 20, 0);
		printf("  clic sur le 1er onglet : actif %d\n", core_active_tab() + 1);
		save("t04_final.png");
		while (core_tab_count() > 0) core_key('W', LMOD_CTRL);
		pump("tous les onglets fermés", 30);
		save("t05_vide.png");
		core_shutdown();
		printf("textures restantes : %ld octets\n", soft_tex_bytes);
		return 0;
	}
	t0 = platform_time();
	core_open(file);
	printf("%-44s %9.1f ms  (%d pages)\n", "ouverture (fz_open + dimensions des pages)", (platform_time() - t0) * 1000, core_page_count());
	pump("premier affichage complet", 120);
	save("01_initial.png");

	/* zoom molette : 7 crans rapides au même endroit (x5) */
	for (i = 0; i < 7; i++) {
		core_wheel(1, 0, W / 3, H / 3, LMOD_CTRL);
		double c = frame_cost();
		if (c > worst) worst = c;
	}
	printf("%-44s %9.2f ms\n", "  coût max d'une image pendant le zoom", worst);
	save("02_zoom_immediat.png");
	pump("zoom x5 : vue entièrement nette", 120);
	save("03_zoom_net.png");

	/* zoom très profond */
	for (i = 0; i < 9; i++) core_wheel(1, 0, W / 2, H / 2, LMOD_CTRL);
	frame_cost();
	pump("zoom x40 : vue entièrement nette", 120);
	save("04_zoom_profond.png");

	/* déplacement (glisser) */
	worst = 0;
	core_mouse_down(BTN_LEFT, 800, 500, 0);
	for (i = 1; i <= 30; i++) {
		core_mouse_move(800 - i * 25, 500 - i * 10, 0);
		double c = frame_cost();
		if (c > worst) worst = c;
	}
	core_mouse_up(BTN_LEFT, 800 - 750, 500 - 300, 0);
	printf("%-44s %9.2f ms\n", "  coût max d'une image pendant le glisser", worst);
	pump("déplacement : vue entièrement nette", 120);
	save("05_deplacement.png");

	/* retour page entière */
	core_char('f');
	frame_cost();
	pump("retour page entière", 120);

	/* navigation entre pages */
	n = core_page_count();
	if (n > 1) {
		double tot = 0, mx = 0;
		int steps = n < 12 ? n - 1 : 12;
		for (i = 0; i < steps; i++) {
			double t;
			core_key(K_PGDN, 0);
			snprintf(name, sizeof name, "page suivante -> %d", core_current_page() + 1);
			t = pump(name, 120);
			tot += t;
			if (t > mx) mx = t;
		}
		printf("%-44s %9.1f ms (max %.1f)\n", "  moyenne page suivante (net)", tot / steps, mx);
		save("06_page_suivante.png");
		core_key(K_PGDN, 0);
		core_key(K_PGUP, 0);
		pump("page précédente (déjà en cache)", 60);
		core_key(K_END, 0);
		pump("dernière page", 120);
		save("07_derniere.png");
	}
	core_char('r');
	pump("rotation 90°", 120);
	save("08_rotation.png");
	core_key(K_F1, 0);
	save("09_aide.png");
	core_key(K_ESC, 0);
	core_char('5');
	save("10_aller_page.png");
	core_key(K_ESC, 0);

	core_shutdown();
	printf("textures restantes : %ld octets\n", soft_tex_bytes);
	return 0;
}
