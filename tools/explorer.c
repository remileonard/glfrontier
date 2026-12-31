/*
 * explorer - look at the galaxy, the star systems and the 3D models of
 * Frontier outside of the game.
 *
 * It contains the whole game (the C translation of fe2.s, and the renderer
 * src/gl.c), but never runs its main loop: it calls the routines it needs
 * one at a time, with call68k. What it shows is therefore exactly what the
 * game would, which also makes it a test bench for the renderer: any model
 * from any angle, in wireframe, next to the original software rendering, or
 * painted one primitive at a time.
 *
 * See usage() for the command line, and draw_help() for the keys.
 */

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <unistd.h>
#include <SDL.h>
#ifdef __APPLE__
#include <OpenGL/gl.h>
#else
#include <GL/gl.h>
#endif

#include "../src/main.h"
#include "../m68000.h"
#include "../host.h"
#include "fixups.h"
#include "../src/screen.h"
#include "../src/input.h"
#include "../src/paths.h"

/* ---- what src/main.c provides to the game --------------------------- */

BOOL bQuitProgram = FALSE;
BOOL bEmulationActive = TRUE;
int delta_x, delta_y, abs_delta_x, abs_delta_y;
void Main_EventHandler () {}

/* ---- calling the 68k code ------------------------------------------- */

extern void Call680x0 (s32 jdest);
extern int Init680x0 ();
extern void Nu_DrawScreen ();

#define D(n)	Regs[n]._s32
#define A(n)	Regs[8+(n)]._s32
#define A6_BASE	__DL5eb6_a6_base

/* offsets from a6, see the top of fe2.s */
#define A6_GAMELOOP_FLAGS	598
#define A6_TIME_OF_DAY		524
#define A6_GALMAP_FLAGS		934
#define A6_MAIN_PALETTE1	15876

static s32 stack_top;

/* Some models are parts of others, never shown on their own: they use points
 * of the whole that are not there. The original renderer can loop for ever on
 * them, or jump anywhere, which aborts: give up then, or after 2 seconds. */
static sigjmp_buf too_long;
static pthread_t main_thread;
static int stuck;
/* the memory of the 68k once started, to put back after that */
static s8 *fresh_ram;

static void on_alarm (int sig)
{
	/* any thread can get it */
	if (!pthread_equal (pthread_self (), main_thread)) pthread_kill (main_thread, sig);
	else siglongjmp (too_long, 1);
}

static void on_abort (int sig) { siglongjmp (too_long, 1); }

static void call68k_with_a6 (s32 routine, s32 a6)
{
	/* showing the picture: not our loops, and not to be interrupted */
	int timed = routine != __DL41b2e_FlipScreen;

	A(5) = __DL45332_a5_jumptab;
	A(6) = a6;
	/* return address: Call680x0 stops there */
	A(7) -= 4;
	wrlong (A(7), 0);
	if (!timed) Call680x0 (routine);
	else if (!sigsetjmp (too_long, 1)) {
		signal (SIGALRM, on_alarm);
		signal (SIGABRT, on_abort);
		alarm (2);
		Call680x0 (routine);
		alarm (0);
	} else {
		alarm (0);
		stuck = 1;
		if (fresh_ram) memcpy (m68kram, fresh_ram, MEM_SIZE);
	}
	signal (SIGABRT, SIG_DFL);
}

static void call68k (s32 routine) { call68k_with_a6 (routine, A6_BASE); }

/* replace a function of the host by another, everywhere the 68k calls it */
static void hook_hcall (HOSTCALL from, HOSTCALL to)
{
	int i;
	for (i = 0; i < 128; i++) if (hcalls[i] == from) {
		hcalls[i] = to;
		return;
	}
	assert (0);
}

static jmp_buf booted;
static void boot_done ()
{
	/* a picture is shown before that, with things still to set up */
	if (rdlong (__DL385cc_primitives_base)) longjmp (booted, 1);
}
static void nothing () {}
/* nothing counts the vblanks here: do not wait for them */
static void idle () { wrword (__DL5eb2_vblank_waits, 0); }
static void draw_screen ();

static void boot ()
{
	extern void Call_PlayMusic (), Call_StopMusic (), Call_IsMusicPlaying (), Call_PlaySFX ();
	int i;

	/* Call_Idle is static, it follows Call_StopMusic */
	for (i = 0; hcalls[i] != Call_StopMusic; i++);
	hcalls[i+1] = idle;

	Init680x0 ();
	hook_hcall (Call_PlayMusic, nothing);
	hook_hcall (Call_StopMusic, nothing);
	hook_hcall (Call_IsMusicPlaying, nothing);
	hook_hcall (Call_PlaySFX, nothing);
	/* Start the game, and stop it when it shows the first picture of the
	 * intro: all is set up. */
	hook_hcall (Nu_DrawScreen, boot_done);
	Regs[15]._u32 = MEM_SIZE;
	if (!setjmp (booted)) Call680x0 (0x1c);
	hook_hcall (boot_done, draw_screen);

	stack_top = A(7) = 0xf0000 - 64;
	call68k (__DL45c22_UseMainGameData);
	call68k (__DL41a3a_SetDefaultPalette);
	wrbyte (A6_BASE + A6_GAMELOOP_FLAGS, 0);

	fresh_ram = malloc (MEM_SIZE);
	if (fresh_ram) memcpy (fresh_ram, m68kram, MEM_SIZE);
}

/* ---- text ----------------------------------------------------------- */

/* Text is drawn on the 320x200 screen of the game, above the 3D view. These
 * are colours of our own, at the end of its palettes (panel: the last 32
 * lines, which have a palette apart). */
enum { WHITE, GREY, GREEN, ORANGE, RED, CYAN, NUM_COLS };
static const int cols[NUM_COLS] = { 0xfff, 0x888, 0x4f6, 0xfa2, 0xf44, 0x6df };
#define FIRST_COL	240
#define PANEL_Y		168

static int text (int x, int y, int col, const char *fmt, ...)
{
	char buf[256], *c;
	va_list ap;

	va_start (ap, fmt);
	vsnprintf (buf, sizeof (buf), fmt, ap);
	va_end (ap);
	/* the game draws the unprintable as control codes */
	for (c = buf; *c; c++) if ((unsigned char) *c < ' ') *c = ' ';
	if (x > 316) return x;
	return DrawStr (x, y, (y >= PANEL_Y ? 1 : FIRST_COL) + col, (unsigned char *) buf, y < PANEL_Y);
}

static void draw_screen ()
{
	int i;
	for (i = 0; i < NUM_COLS; i++) MainPalette[FIRST_COL + i] = cols[i];
	len_main_palette = 256;
	mouse_shown = 1;
	Nu_DrawScreen ();
}

static void begin_frame ()
{
	int i;

	A(7) = stack_top;
	wrword (__Dgl_renderer_on, use_renderer != R_OLD);
	for (i = 0; i < NUM_COLS; i++) wrword (__DL9cfa_panel_palette + 2 + 2*i, cols[i]);
	wrword (__DL9cfa_panel_palette, 0);
	call68k (__DL385ea_Clear3DView);
}

/* start of the 2D: the 3D objects have been given */
static void begin_text ()
{
	A(1) = A6_BASE + A6_MAIN_PALETTE1;
	call68k (__DL2ecc2_MakePalette);
	call68k (__DN34174_FillBlueLogscreen);
	memset (LOGSCREEN2 + 320*PANEL_Y, use_renderer == R_OLD ? 0 : 255, 320*32);
	if (use_renderer == R_OLD) call68k (__DFn_Draw3DView);
}

static void end_frame ()
{
	call68k (__DL41b2e_FlipScreen);
}

/* ---- objects -------------------------------------------------------- */

#define OBJ_SIZE	286
#define STACK_USED	0x2000	/* below them, by the models */
#define OBJ_VARS	114	/* words the models read: animations, gear... */
#define NUM_VARS	32
#define OBJ_NAME	246

static struct {
	int model;
	float yaw, pitch;		/* of the object */
	float sun_yaw, sun_pitch;
	double distance;		/* in radiuses */
	u32 seed;
	int vars[NUM_VARS];
	int var;			/* being edited */
	int spin;
	char name[32];
} obj;

static int num_models ()
{
	/* the table of offsets ends where the first model starts */
	static int n;
	int i, first = 0xffff;
	if (n) return n;
	for (i = 0; 2*i < first; i++) {
		int o = (u16) rdword (__DL1afae_gamedata1 + 2*i);
		if (o && o < first) first = o;
	}
	return n = i;
}

static int model_word (int model, int w)
{
	return (s16) rdword (__DL1afae_gamedata1 +
			(u16) rdword (__DL1afae_gamedata1 + 2*model) + 2*w);
}

static double model_radius (int model)
{
	int e = model_word (model, 5) + model_word (model, 6);
	/* some are lights with no size to speak of */
	return ldexp ((u16) model_word (model, 7), e > 40 ? 10 : e);
}

/* what it looks like, without the rings and moons the above allows for */
static double surface_radius (int model)
{
	int e = model_word (model, 5) + model_word (model, 6);
	return e > 40 ? 0 : ldexp ((u16) model_word (model, 11), e - 8);
}

/* all those from 63 up to the first that is a building again */
static int is_planet (int model)
{
	return model == 59 || model == 61 || (model >= 63 && model < 84);
}

static const char *model_name (int model)
{
	static const char *names[] = {
		"?", "?", "?", "Proximity mine", "Proximity mine", "Missile",
		"Smart missile", "Naval missile", "Nuclear missile",
		"Escape capsule", "Interplanetary Shuttle", "Lifter", "Osprey",
		"Falcon", "Hawk", "Kestrel", "Eagle", "Eagle II", "Eagle III",
		"Sidewinder", "Krait", "Gecko", "Adder", "Viper", "Cobra Mk I",
		"Moray Starboat", "Cobra Mk III", "Constrictor", "Asp",
		"Transporter", "Lion Transport", "Tiger", "Imperial Courier",
		"Python", "Imperial Trader", "Anaconda", "Puma Shuttle", "Boa",
		"Panther Clipper", "Thargoid", "Lynx Bulk Carrier",
		"Long Range Cruiser", "Orbital station (Lave)",
		"Orbital station (hoop)", "Orbital city", "Starport 1",
		"Starport 2", "Starport 3", "Starport 4", "Starport 5",
		"Starport 6", "Base 1", "Base 2", "Base 3", "Base 4",
		"Installation 1", "Installation 2", "Installation 3",
		"Installation 4", NULL, "MB4 Mining Machine", NULL, "Asteroid"
	};
	if (model < (int) (sizeof (names) / sizeof (names[0])) && names[model]) return names[model];
	return is_planet (model) ? "Planet or star" : "Part, or unknown";
}

static void reset_object ()
{
	int i;
	obj.yaw = 0.6f; obj.pitch = 0.35f;
	obj.sun_yaw = -0.7f; obj.sun_pitch = 0.5f;
	obj.distance = is_planet (obj.model) ? 3.5 : 1.8;
	for (i = 0; i < NUM_VARS; i++) obj.vars[i] = (s16) rdword (__DL787da + OBJ_VARS + 2*i);
	obj.seed = rdlong (__DL787da + 118);
	obj.var = 0;
	debug_prim_limit = -1;
}

static void show_model (int model)
{
	int n = num_models ();
	obj.model = (model % n + n) % n;
	obj.name[0] = 0;
	reset_object ();
}

static void wr64 (int low, int high, double v)
{
	Sint64 i = (Sint64) v;
	wrlong (low, (s32) i);
	wrlong (high, (s32) (i >> 32));
}

struct Placed {
	int model;
	u32 seed;
	const char *name;	/* written on some, or NULL */
	const int *vars;	/* or NULL */
	/* From here, x right, y up, z ahead. Turn: the rows are x, y and z of
	 * the view, the columns the axes of the model. */
	double at[3], turn[3][3];
	double light[3];	/* the way it goes */
};

/* Put a model in the 3D view, with the routine that shows everything in
 * flight: L390f2, given the object in a6 and who looks at it in a3. */
static void put_model (const struct Placed *w)
{
	/* the colours light adds to a surface, from facing the sun to away */
	static const u16 tints[8] = { 0x777, 0x777, 0x666, 0x555, 0x444, 0x333, 0x222, 0x111 };
	int i, j, viewer = A(7) - OBJ_SIZE, o = viewer - OBJ_SIZE;

	for (i = 0; i < OBJ_SIZE; i++) {
		int b = rdbyte (__DL787da + i);
		wrbyte (o + i, b);
		wrbyte (viewer + i, b);
	}
	if (w->vars) for (i = 0; i < NUM_VARS; i++) wrword (o + OBJ_VARS + 2*i, w->vars[i]);
	if (w->name) for (i = 0; i < 31; i++) {
		wrbyte (o + OBJ_NAME + i, w->name[i]);
		if (!w->name[i]) break;
	}
	for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) {
		wrword (o + 6*i + 2*j, (int) (w->turn[i][j] * 32512.0));
		wrword (viewer + 6*i + 2*j, i == j ? 32512 : 0);
	}
	/* 64 bit positions, low halves first; both relative to the same thing */
	for (i = 0; i < 3; i++) {
		wr64 (viewer + 44 + 4*i, viewer + 56 + 4*i, 0);
		wr64 (o + 44 + 4*i, o + 56 + 4*i, w->at[i]);
	}
	for (i = 0; i < 2; i++) {
		int p = i ? viewer : o;
		wrbyte (p + 68, 1);
		wrbyte (p + 69, 0);
		wrword (p + 88, 0);
		wrbyte (p + 93, 2 + i);
	}
	wrword (o + 90, 2*w->model);
	wrlong (o + 118, w->seed);

	for (i = 0; i < 3; i++) wrword (__DL60e2_lighting_vector + 2*i, (int) (32512.0 * w->light[i]));
	for (i = 0; i < 8; i++) wrword (__DL60f6_light_tint_table + 2*i, tints[i]);

	/* what a part lacks is then the same every time: nothing */
	memset (m68kram + o - STACK_USED, 0, STACK_USED);
	A(7) = o;
	A(3) = viewer;
	call68k_with_a6 (__DL390f2, o);
	A(7) = stack_top;
}

static void put_object ()
{
	double cy = cos (obj.yaw), sy = sin (obj.yaw), cp = cos (obj.pitch), sp = sin (obj.pitch);
	struct Placed w = {
		obj.model, obj.seed, NULL, obj.vars,
		{ 0, 0, model_radius (obj.model) * obj.distance },
		{ { cy, sy*sp, sy*cp }, { 0, cp, -sp }, { -sy, cy*sp, cy*cp } },
		{ -sin (obj.sun_yaw) * cos (obj.sun_pitch), -sin (obj.sun_pitch), cos (obj.sun_yaw) * cos (obj.sun_pitch) }
	};
	put_model (&w);
}

static const char *renderer_name ()
{
	static const char *names[R_MAX] = { "original", "wireframe", "OpenGL" };
	return names[use_renderer];
}

static int help;

static void draw_help (const char *const *lines)
{
	int y = 14;
	for (; *lines; lines += 2, y += 10) {
		text (8, y, CYAN, "%s", lines[0]);
		text (90, y, WHITE, "%s", lines[1]);
	}
}

static const char *const object_help[] = {
	"Left Right", "previous, next model",
	"Drag", "turn the object",
	"Right drag", "move the sun",
	"Wheel, + -", "distance",
	"R", "OpenGL, original, wireframe",
	"Space", "turn on its own",
	"B N", "one primitive less, more (with shift: 10)",
	"A", "all the primitives again",
	"Up Down", "choose a variable of the model",
	"C V", "change it (with shift: 256)",
	"S", "another random seed (planets, asteroids)",
	"Backspace", "reset all of it",
	"P", "save a picture",
	"Tab, Esc", "galaxy, back",
	NULL
};

static void draw_object ()
{
	int m = obj.model;

	stuck = 0;
	begin_frame ();
	put_object ();
	begin_text ();

	text (4, 3, WHITE, "%s", obj.name[0] ? obj.name : model_name (m));
	text (4, 171, GREEN, "Model %d of %d", m, num_models ());
	text (4, 180, WHITE, "%d vertices, radius %.0f, distance %.2f", (u16) model_word (m, 2) / 32,
			model_radius (m), obj.distance);
	text (4, 189, GREY, "Seed %08x", obj.seed);
	text (100, 189, ORANGE, "Var %d: 0x%04x", obj.var, obj.vars[obj.var] & 0xffff);
	text (232, 171, CYAN, "%s", renderer_name ());
	/* that of the previous picture: this one is yet to be drawn */
	if (use_renderer != R_OLD) {
		if (debug_prim_limit < 0) text (232, 180, WHITE, "%d primitives", debug_prim_count);
		else text (232, 180, RED, "Primitive %d", debug_prim_limit);
		if (debug_prim_limit >= 0) text (232, 189, RED, "%s", Nu_PrimName (debug_prim_last));
	}
	if (debug_prim_limit < 0 || use_renderer == R_OLD) text (232, 189, GREY, "H: help");
	if (stuck) text (4, 14, RED, "The 68k code got stuck on this");
	if (help) draw_help (object_help);
	end_frame ();
}

/* ---- the galaxy ------------------------------------------------------ */

/* The same calculations as L8444a_StarSystemsViewDrawSystems and L84700:
 * nothing of this is stored, each sector is worked out from its position. */

#define GALAXY		8192	/* sectors, across */
#define SOL_X		0x1718
#define SOL_Y		0x1524
#define NUM_CORE	47	/* sectors made by hand, around the Sun */
#define MAX_STARS	63

struct Star {
	float x, y, z;		/* in the sector, -0.5 to 0.5 */
	int type, multiple;
};

static u16 rol16 (u16 v, int n)
{
	n &= 15;
	return n ? v << n | v >> (16-n) : v;
}

static u32 rol32 (u32 v, int n) { return v << n | v >> (32-n); }

static int density (int x, int y)
{
	int X = (x << 3) & 0xffff, Y = (y << 3) & 0xffff;
	int fx = (X & 0x1ff) << 6, fy = (Y & 0x1ff) << 6;
	int m = __DL8adc0_galaxy_bmp + ((Y & 0xfe00) >> 2) + (X >> 9);
	int p = (u8) rdbyte (m), q = (u8) rdbyte (m+1);
	int r = (u8) rdbyte (m+128), s = (u8) rdbyte (m+129);
	int fxy = (fx * fy * 2u) >> 16;
	u32 d = (p << 16) + ((q-p)*fx + (r-p)*fy + (s-q+p-r)*fxy) * 2;

	d = (d >> 8) & 0xffff;
	m = ((((d + fx) & 0xffff) ^ fxy) >> 4) & 0xfe;
	return d * (u16) rdword (__DL8abfc + m) >> 16;
}

/* -1 if the sector was not made by hand */
static int core_sector (int x, int y)
{
	int i, xy = x << 16 | y;
	for (i = 0; i < NUM_CORE; i++)
		if (rdlong (__DL8460c_core_systems_sector - 4*(NUM_CORE-i)) == xy) return i;
	return -1;
}

static int sector_stars (int x, int y, struct Star *st)
{
	int core, i, n, pos, info;
	u32 d0, d1;

	if (x < 0 || y < 0 || x >= GALAXY || y >= GALAXY) return 0;

	core = core_sector (x, y);
	if (core >= 0) {
		pos = rdword (__DL84736 + 2*core);
		n = (rdword (__DL84736 + 2*core + 2) - pos) / 2;
	} else {
		n = density (x, y) >> 10;
		if (n > MAX_STARS-1) n = MAX_STARS-1;
		pos = 0;
	}
	if (!st) return n;

	d0 = x << 16 | y;
	d1 = y << 16 | x;
	for (i = -3; i < n; i++) {
		u32 p;
		if (core >= 0) {
			if (i < 0) continue;
			p = rdlong (__DL8211e + 2*pos + 4*i);
			info = rdword (__DL822f2 + pos + 2*i);
			st[i].type = info & 0x1e;
			st[i].multiple = (info >> 8) & 7;
		} else {
			d1 += d0;
			d0 = rol32 (d0, 3) + d1;
			d1 = rol32 (d1, 5);
			if (i < 0) continue;
			p = d0 & 0xffffff;
			p = (p & 0xffff0000) | (u16) ((s16) p >> 1);
			p = (p & 0xffffff00) | (u8) ((s8) p >> 1);
			st[i].multiple = rdbyte (__DL84510 + (d1 & 31));
			st[i].type = rdbyte (__DL84530_StaticSysPositions + ((d1 >> 16) & 31));
		}
		st[i].z = (s8) (p >> 16) / 128.0f;
		st[i].y = (s8) (p >> 8) / 128.0f;
		st[i].x = (s8) p / 128.0f;
	}
	return n;
}

static void get_name (int x, int y, int i, char *name)
{
	int core = core_sector (x, y), k;
	u16 a, b;
	char *start = name;

	if (core >= 0) {
		int o = rdword (__DL84736 + 2*core) + 2*i;
		int s = __DL823dc + rdword (__DL823dc + o);
		for (k = 0; k < 31 && (name[k] = rdbyte (s+k)); k++);
		name[k] = 0;
		return;
	}
	a = x + i; b = y + a;
	a = rol16 (a, 3) + b;
	b = rol16 (b, 5) + a;
	b = rol16 (b, 4);
	a = rol16 (a, i) + b;
	for (k = 0; k < 3; k++) {
		int s = __DL84830 + (a & 0x7c);
		while ((*name = rdbyte (s++))) name++;
		a = rol16 (a, 11);
	}
	*start -= 'a' - 'A';
}

/* "Type 'M' red star"... kinds of stars and planets, as numbered by the game */
static const char *kind_name (int kind)
{
	static char buf[80];
	int k, s;
	if (kind == 0) return "Centre of gravity";
	if (kind == 0x46) return "Starport";
	s = __DL823dc + rdword (__DL823dc + 2*117 + (kind & ~1));
	for (k = 0; k < 79 && (buf[k] = rdbyte (s+k)); k++);
	buf[k] = 0;
	return buf;
}

/* colour of a type of star, 0xrgb: the table of the game's own map */
static int star_colour (int type)
{
	return (u16) rdword (__DL39f9c + type) >> 4;
}

/* kind (as in kind_name) of the main star */
static int star_kind (int type) { return 0x24 + type; }

static struct {
	double x, y;		/* centre of the map, in sectors */
	double scale;		/* lines of the 320x200 screen per sector */
	int sel_x, sel_y, sel;	/* chosen star */
	char find[32];
	int typing;
	const char *message;
} map = { SOL_X, SOL_Y, 24.0, SOL_X, SOL_Y, 0 };

static GLuint galaxy_tex;

static void make_galaxy_tex ()
{
	static unsigned char t[128*128];
	int i;
	for (i = 0; i < 128*128; i++) t[i] = rdbyte (__DL8adc0_galaxy_bmp + i);
	glGenTextures (1, &galaxy_tex);
	glBindTexture (GL_TEXTURE_2D, galaxy_tex);
	glPixelStorei (GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D (GL_TEXTURE_2D, 0, GL_LUMINANCE, 128, 128, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, t);
	glPixelStorei (GL_UNPACK_ALIGNMENT, 4);
	glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
	glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
}

static double map_px (double x) { return 160.0 + (x - map.x) * map.scale; }
static double map_py (double y) { return 84.0 - (y - map.y) * map.scale; }

/* distance to a star, in light years: a sector is 8 of them wide */
static double distance_from_sun (int x, int y, const struct Star *st)
{
	struct Star sun[MAX_STARS];
	double dx, dy, dz;
	sector_stars (SOL_X, SOL_Y, sun);
	dx = x + st->x - SOL_X - sun[0].x;
	dy = y + st->y - SOL_Y - sun[0].y;
	dz = st->z - sun[0].z;
	return 8.0 * sqrt (dx*dx + dy*dy + dz*dz);
}

static const char *const map_help[] = {
	"Drag, arrows", "move",
	"Wheel, + -", "zoom",
	"Click", "choose a star",
	"Enter", "look at its system (or double click)",
	"F", "find a system by name, from the centre",
	"Home", "back to the Sun",
	"Tab", "3D models",
	"P", "save a picture",
	NULL
};

#define NAMES_SCALE	40.0
#define STARS_SCALE	5.0

static void draw_map ()
{
	struct Star st[MAX_STARS];
	char name[32];
	int x, y, i, n, x0, x1, y0, y1;
	double w = 160.0 / map.scale, h = 84.0 / map.scale;
	int stars = map.scale >= STARS_SCALE;

	begin_frame ();
	begin_text ();
	if (use_renderer == R_OLD) memset (LOGSCREEN2, 255, 320*200);

	glMatrixMode (GL_PROJECTION);
	glPushMatrix ();
	glLoadIdentity ();
	glOrtho (0, 320, 168, 0, -1, 1);
	glClearColor (0, 0, 0.06f, 0);
	glClear (GL_COLOR_BUFFER_BIT);

	/* the density: what the numbers of stars are worked out from */
	{
		double s = 1.0 / 64.0 / 128.0;
		float l = stars || help ? 0.25f : 1.0f;
		if (!galaxy_tex) make_galaxy_tex ();
		glEnable (GL_TEXTURE_2D);
		glBindTexture (GL_TEXTURE_2D, galaxy_tex);
		glTexEnvi (GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glColor3f (l, l * 0.88f, l * 0.8f);
		glEnable (GL_BLEND);
		glBlendFunc (GL_ONE, GL_ONE);
		glBegin (GL_QUADS);
#define CORNER(gx, gy) glTexCoord2d ((gx)*s + 0.5/128, (gy)*s + 0.5/128); glVertex2d (map_px (gx), map_py (gy))
		CORNER (0, 0); CORNER (GALAXY, 0); CORNER (GALAXY, GALAXY); CORNER (0, GALAXY);
		glEnd ();
		glBlendFunc (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glDisable (GL_BLEND);
		glDisable (GL_TEXTURE_2D);
	}

	if (stars && !help) {
		x0 = floor (map.x - w); x1 = ceil (map.x + w);
		y0 = floor (map.y - h); y1 = ceil (map.y + h);
		glColor3f (0.0f, 0.22f, 0.12f);
		glBegin (GL_LINES);
		for (x = x0; x <= x1; x++) {
			glVertex2d (map_px (x-0.5), 0); glVertex2d (map_px (x-0.5), 168);
		}
		for (y = y0; y <= y1; y++) {
			glVertex2d (0, map_py (y-0.5)); glVertex2d (320, map_py (y-0.5));
		}
		glEnd ();
		glEnable (GL_POINT_SMOOTH);
		glEnable (GL_BLEND);
		for (y = y0; y <= y1; y++) for (x = x0; x <= x1; x++) {
			n = sector_stars (x, y, st);
			for (i = 0; i < n; i++) {
				double px = map_px (x + st[i].x), py = map_py (y + st[i].y);
				int c = star_colour (st[i].type);
				int chosen = x == map.sel_x && y == map.sel_y && i == map.sel;
				if (px < 0 || px >= 320 || py < 0 || py >= 168) continue;
				if (chosen) {
					glColor3f (0, 0.8f, 0);
					glPointSize (screen_h / 40.0f);
					glBegin (GL_POINTS); glVertex2d (px, py); glEnd ();
				}
				glColor3f ((c >> 8 & 15) / 15.0f, (c >> 4 & 15) / 15.0f, (c & 15) / 15.0f);
				glPointSize (screen_h / 200.0f * (1.0f + st[i].type * 0.1f) *
						(map.scale > 20 ? 2.0f : 1.0f));
				glBegin (GL_POINTS); glVertex2d (px, py); glEnd ();
				if (!help && (map.scale >= NAMES_SCALE || chosen) && py > 3 && py < 160 && px < 300) {
					get_name (x, y, i, name);
					text (px + 3, py - 4, chosen ? GREEN : GREY, "%s", name);
				}
			}
		}
		glDisable (GL_POINT_SMOOTH);
		glDisable (GL_BLEND);
	} else if (!help) {
		/* where the Sun is */
		glColor3f (0.3f, 1.0f, 0.4f);
		glBegin (GL_LINE_LOOP);
		for (i = 0; i < 16; i++) glVertex2d (map_px (SOL_X) + 3*cos (i*M_PI/8), map_py (SOL_Y) + 3*sin (i*M_PI/8));
		glEnd ();
		text (map_px (SOL_X) + 6, map_py (SOL_Y) - 4, GREEN, "Sun");
	}
	glPopMatrix ();
	glMatrixMode (GL_MODELVIEW);

	n = sector_stars (map.sel_x, map.sel_y, st);
	if (map.sel < n) {
		get_name (map.sel_x, map.sel_y, map.sel, name);
		text (4, 171, GREEN, "%s", name);
		text (4, 180, WHITE, "Sector %d,%d", map.sel_x - SOL_X, map.sel_y - SOL_Y);
		text (90, 180, WHITE, "%.2f light years from the Sun",
				distance_from_sun (map.sel_x, map.sel_y, &st[map.sel]));
		text (90, 171, ORANGE, "%s%s", st[map.sel].multiple ? "Multiple. " : "",
				kind_name (star_kind (st[map.sel].type)));
	}
	if (map.typing) text (4, 189, CYAN, "Find: %s_", map.find);
	else if (map.message) text (4, 189, RED, "%s", map.message);
	else text (4, 189, GREY, "Enter: system   Tab: 3D models   F: find   H: help");
	if (help) draw_help (map_help);
	end_frame ();
}

static void choose_star (int px, int py)
{
	struct Star st[MAX_STARS];
	double best = 64.0;
	int x, y, i, n, cx, cy;

	if (map.scale < STARS_SCALE || py >= 168) return;
	cx = floor (map.x + (px - 160) / map.scale + 0.5);
	cy = floor (map.y - (py - 84) / map.scale + 0.5);
	for (y = cy-1; y <= cy+1; y++) for (x = cx-1; x <= cx+1; x++) {
		n = sector_stars (x, y, st);
		for (i = 0; i < n; i++) {
			double dx = map_px (x + st[i].x) - px, dy = map_py (y + st[i].y) - py;
			if (dx*dx + dy*dy >= best) continue;
			best = dx*dx + dy*dy;
			map.sel_x = x; map.sel_y = y; map.sel = i;
		}
	}
}

/* Look for a name, sector after sector further from the centre of the map.
 * First for exactly this one, else for one that starts like this. */
static int find_star_like (const char *what, int whole)
{
	char name[32];
	int cx = floor (map.x + 0.5), cy = floor (map.y + 0.5), r, x, y, i, n;

	for (r = 0; r < (whole ? 150 : 300); r++)
		for (y = cy-r; y <= cy+r; y++)
			for (x = cx-r; x <= cx+r; x += (y == cy-r || y == cy+r || r == 0) ? 1 : 2*r) {
				n = sector_stars (x, y, NULL);
				for (i = 0; i < n; i++) {
					get_name (x, y, i, name);
					if (whole ? SDL_strcasecmp (name, what) : SDL_strncasecmp (name, what, strlen (what))) continue;
					if (x == map.sel_x && y == map.sel_y && i == map.sel) continue;
					map.x = map.sel_x = x;
					map.y = map.sel_y = y;
					map.sel = i;
					if (map.scale < 24) map.scale = 24;
					return 1;
				}
			}
	return 0;
}

static int find_star (const char *what)
{
	return find_star_like (what, 1) || find_star_like (what, 0);
}

/* ---- star systems ---------------------------------------------------- */

#define MAX_BODIES	60
#define BODY_SIZE	64

struct Body {
	char name[31];
	int kind, model, parent, depth, temperature;
	u32 seed;
	/* the orbit, a circle around the parent: radius in millimetres, period
	 * in seconds, where it is at time 0 and how much it leans (65536 for a
	 * whole turn). Not for starports, which are on the ground. */
	double radius, period;
	int phase, lean;
	/* how it turns on itself: 2^(spin-1) times a day, 0 if not, and how
	 * much its axis leans */
	int spin, axis;
	u32 speed;		/* turns a day, times 2^29 */
};

static struct {
	struct Body body[MAX_BODIES+1];
	int n, sel, top;
	char name[32];
	int list;		/* names rather than a picture */
	int focus;		/* the body in the middle */
	/* where from: around it, and how far from its centre, in mm */
	float yaw, tilt;
	double distance;
	/* on the way there: what is left of where it was seen from */
	Uint32 left_at;
	double from_distance, from_centre[3], from_view[3][3];
	unsigned long long time; /* like the clock of the game: days, times 2^32 */
	int running, speed;	/* of time */
} sys;

/* 1 January 3200, midday: the start of the game */
#define FIRST_DAY	0x11d5a0
#define START_TIME	((unsigned long long) FIRST_DAY << 32 | 0x80000000u)

#define KIND_STAR	0x24	/* from this one */
#define KIND_STATION	0x40
#define KIND_STARPORT	0x46

/* the numbers of the 68k code: 15 bits, and a power of two */
static double rdfloat (int adr)
{
	return ldexp ((s16) rdword (adr) / 32768.0, (s16) rdword (adr + 2));
}

/* Turns a day from the period, like l46916 - l46956. It is not accurate, and
 * the clock starts 3200 years before the game: only by losing the same bits
 * are the planets where the game has them. */
static u32 orbit_speed (int adr)
{
	int m = (s16) rdword (adr), e = (s16) rdword (adr + 2), q, shift = -18 - e;

	if (m <= 0) return 0;
	for (; m < 0x4000; m <<= 1) shift++;
	q = (0x5460 << 14) / m;
	if (q < 0x4000) { q <<= 1; shift--; }
	shift = 0x20 - (shift + 1 + 0x40);
	return shift < 0 ? 0xffffffff : shift > 31 ? 0 : (u32) q << 17 >> shift;
}

/* have the game work out a system (L4b31e does the same) */
static void load_system (int x, int y, int i)
{
	int buf, k, o;

	sys.n = sys.sel = sys.top = sys.focus = 0;
	get_name (x, y, i, sys.name);
	A(7) = stack_top;
	buf = A(7) = A(7) - BODY_SIZE*(MAX_BODIES+1);
	for (k = 0; k < BODY_SIZE*(MAX_BODIES+1); k += 4) wrlong (buf + k, 0);

	D(0) = 3;	/* describe the system in d1, for L4655a */
	D(1) = y << 19 | x << 6 | i;
	call68k (__DL83b46);
	D(4) = rdlong (A6_BASE + A6_TIME_OF_DAY);
	D(5) = rdlong (A6_BASE + A6_TIME_OF_DAY + 4);
	D(2) = 0;
	A(0) = buf;
	call68k (__DL4655a);
	A(7) = stack_top;

	for (o = buf; sys.n < MAX_BODIES && rdlong (o); o += BODY_SIZE) {
		struct Body *b = &sys.body[sys.n];
		for (k = 0; k < 30 && (b->name[k] = rdbyte (o + 34 + k)); k++);
		b->name[k] = 0;
		b->seed = rdlong (o + 4);
		b->parent = (s16) rdword (o + 8) - 1;
		b->kind = rdword (o + 10);
		b->model = (u16) rdword (o + 12) / 2;
		b->temperature = (s16) rdword (o + 32);
		b->radius = rdfloat (o + 14);
		b->phase = (u16) rdword (o + 18);
		b->period = rdfloat (o + 20);
		b->speed = orbit_speed (o + 20);
		b->lean = (s16) rdword (o + 30);
		b->spin = rdbyte (o + 58);
		b->axis = (s16) rdword (o + 62);
		b->depth = b->parent >= 0 && b->parent < sys.n ? sys.body[b->parent].depth + 1 : 0;
		sys.n++;
	}
}

static const char *const system_help[] = {
	"Drag", "turn around",
	"Wheel, + -", "closer, further",
	"Click, Up Down", "choose a body",
	"Right", "go to it (or double click)",
	"Left", "step back",
	"Enter", "look at its model",
	"Space", "let time go by, or stop it",
	"C V", "slower, faster",
	"L", "list, or picture",
	"Backspace", "back to 3200",
	"P", "save a picture",
	"Esc, Tab", "galaxy",
	NULL
};

#define SYS_LINES	15
#define AU		1.495979e14	/* mm */
#define FLIGHT_TIME	1500		/* ms */
/* pixels of the 320x200 screen for something as wide as it is far: 36.5
 * degrees for the 168 lines, like the renderer */
#define FOCAL		(84.0 / tan (36.5 * M_PI / 360.0))

static const double sys_speeds[] = { 1/24.0, 0.25, 1, 5, 20, 100, 500, 2500 };	/* days a second */
#define NUM_SPEEDS	((int) (sizeof (sys_speeds) / sizeof (sys_speeds[0])))

/* Where everything is, worked out for each picture by place_bodies. In the
 * system: from its centre, in mm, y being up. */
static struct Shown {
	double at[3], turn[3][3];	/* in the system */
	double seen[3];			/* from here: x right, y up, z ahead */
	double x, y, r;			/* on the 320x200 screen */
	double orbit;			/* radius there, more or less */
	int shown, hidden;		/* hidden behind another */
} sys_at[MAX_BODIES+1];
static double sys_view[3][3], sys_centre[3], sys_distance;

static void apply (const double m[3][3], const double v[3], double out[3])
{
	int i;
	for (i = 0; i < 3; i++) out[i] = m[i][0]*v[0] + m[i][1]*v[1] + m[i][2]*v[2];
}

static void multiply (const double a[3][3], const double b[3][3], double out[3][3])
{
	int i, j;
	for (i = 0; i < 3; i++) for (j = 0; j < 3; j++)
		out[i][j] = a[i][0]*b[0][j] + a[i][1]*b[1][j] + a[i][2]*b[2][j];
}

static double length (const double v[3]) { return sqrt (v[0]*v[0] + v[1]*v[1] + v[2]*v[2]); }

static double body_radius (const struct Body *b)
{
	double r;
	if (!b->kind || b->model >= num_models ()) return 0;
	r = b->kind >= KIND_STATION ? 0 : surface_radius (b->model);
	return r > 0 ? r : model_radius (b->model);
}

/* for those too far to be more than a dot */
static int body_colour (const struct Body *b)
{
	static const int cols[KIND_STAR/2] = {
		0x555, 0x987, 0x999, 0xa98, 0xb85, 0xe72, 0xca6, 0xc95, 0x9bb,
		0xc63, 0x49e, 0x5b7, 0xdc8, 0x7bd, 0xda7, 0xc97, 0xb86, 0x844
	};
	return b->kind >= KIND_STATION ? 0x6df : b->kind >= KIND_STAR ?
		star_colour (b->kind - KIND_STAR) : cols[b->kind/2];
}

/* radius of the widest orbit around a body, 0 if nothing goes around it */
static double widest_orbit (int i)
{
	double w = 0;
	int k;
	for (k = i+1; k < sys.n; k++)
		if (sys.body[k].parent == i && sys.body[k].kind != KIND_STARPORT) w = MAX (w, sys.body[k].radius);
	return w;
}

/* from how far to look at a body, or at all that goes around it */
static double near_distance (int i)
{
	/* the buildings are all in the middle of a starport */
	return (sys.body[i].kind == KIND_STARPORT ? 0.2 : 4.2) * MAX (body_radius (&sys.body[i]), 1e3);
}
static double wide_distance (int i) { return MAX (near_distance (i), 3.4 * widest_orbit (i)); }

static void reset_system_view ()
{
	sys.time = START_TIME;
	sys.running = 0;
	sys.speed = 2;
	sys.yaw = 0;
	sys.tilt = 0.9f;
	sys.focus = 0;
	sys.left_at = 0;
	if (sys.n) sys.distance = wide_distance (0);
}

/* where a body is on its orbit, from its parent (L37b9a, from L459c0) */
static void orbit_point (const struct Body *b, double angle, double out[3])
{
	double lean = b->lean * M_PI / 32768.0;
	out[0] = -b->radius * cos (lean) * sin (angle);
	out[1] = b->radius * sin (lean) * sin (angle);
	out[2] = b->radius * cos (angle);
}

static double orbit_angle (const struct Body *b)
{
	/* (time * speed * 8) >> 32, but 64 bits are not enough for that */
	u32 days = sys.time >> 32, part = sys.time;
	u32 a = days * b->speed * 8 + (u32) ((unsigned long long) part * b->speed >> 29);
	return (a + ((u32) b->phase << 16)) * (2 * M_PI / 4294967296.0);
}

/* the 68k makes the matrices: X and Y or X and Z angles */
static void turn68k (s32 routine, int a, int b, double out[3][3])
{
	int i, m = stack_top - 64;
	A(7) = m;
	A(1) = m;
	D(0) = a & 0xffff;
	D(1) = b & 0xffff;
	call68k (routine);
	A(7) = stack_top;
	for (i = 0; i < 9; i++) out[i/3][i%3] = (s16) rdword (m + 2*i) / 32768.0;
}

static void locate_body (int i)
{
	struct Body *b = &sys.body[i];
	struct Shown *w = &sys_at[i], *parent = b->parent >= 0 ? &sys_at[b->parent] : NULL;
	double from[3] = { 0, 0, 0 }, m[3][3];
	int k;

	if (b->kind == KIND_STARPORT && parent) {
		/* On the ground, and turning with it (l46a10). Upwards there is
		 * the second axis of the model. */
		double up[3], r = body_radius (&sys.body[b->parent]);
		turn68k (__DL37ab6_MakeRotXZMatrix, b->phase - 0x4000, b->lean, m);
		multiply (parent->turn, m, w->turn);
		for (k = 0; k < 3; k++) up[k] = w->turn[k][1];
		for (k = 0; k < 3; k++) from[k] = r * up[k] / length (up);
	} else {
		int turned = b->spin ? (u32) sys.time << (b->spin - 1) >> 16 : 0;
		if (b->kind >= KIND_STATION) turn68k (__DL379d6_MakeRotXYMatrix, turned, b->axis, w->turn);
		else turn68k (__DL379d6_MakeRotXYMatrix, b->axis, turned, w->turn);
		if (parent) orbit_point (b, orbit_angle (b), from);
	}
	for (k = 0; k < 3; k++) w->at[k] = from[k] + (parent ? parent->at[k] : 0);
}

/* the camera: around the body in the middle, or on its way there */
static void place_camera ()
{
	double cy = cos (sys.yaw), sy = sin (sys.yaw), ct = cos (sys.tilt), st = sin (sys.tilt);
	double v[3][3] = { { cy, 0, sy }, { -sy*st, ct, cy*st }, { -sy*ct, -st, cy*ct } };
	const struct Shown *f = &sys_at[sys.focus];
	Uint32 passed = SDL_GetTicks () - sys.left_at;
	int i, k;

	if (sys.body[sys.focus].kind == KIND_STARPORT) {
		/* up is not the same everywhere on a planet */
		double back[3][3], n[3][3];
		for (i = 0; i < 3; i++) for (k = 0; k < 3; k++) back[i][k] = f->turn[k][i];
		multiply (v, back, n);
		memcpy (v, n, sizeof (v));
	}
	sys_distance = sys.distance;
	memcpy (sys_centre, f->at, sizeof (sys_centre));
	if (sys.left_at && passed < FLIGHT_TIME) {
		double t = (double) passed / FLIGHT_TIME, d0 = sys.from_distance, d1 = sys.distance, left;
		t = t*t*(3 - 2*t);
		sys_distance = d0 * pow (d1/d0, t);
		/* keep both in sight: move across as fast as it gets bigger */
		left = MAX (d0, d1) > 1.5 * MIN (d0, d1) ? (sys_distance - d1) / (d0 - d1) : 1 - t;
		for (k = 0; k < 3; k++) sys_centre[k] += sys.from_centre[k] * left;
		for (i = 0; i < 3; i++) for (k = 0; k < 3; k++) v[i][k] = v[i][k]*t + sys.from_view[i][k]*(1-t);
	} else sys.left_at = 0;
	/* make it a rotation again */
	{
		double *x = v[0], *y = v[1], *z = v[2], dot, len = length (z);
		if (len < 1e-3) { z[0] = z[1] = 0; z[2] = len = 1; }
		for (k = 0; k < 3; k++) z[k] /= len;
		dot = y[0]*z[0] + y[1]*z[1] + y[2]*z[2];
		for (k = 0; k < 3; k++) y[k] -= dot * z[k];
		len = length (y);
		if (len < 1e-3) { y[0] = 1 - z[0]*z[0]; y[1] = -z[0]*z[1]; y[2] = -z[0]*z[2]; len = MAX (1e-6, length (y)); }
		for (k = 0; k < 3; k++) y[k] /= len;
		x[0] = y[1]*z[2] - y[2]*z[1];
		x[1] = y[2]*z[0] - y[0]*z[2];
		x[2] = y[0]*z[1] - y[1]*z[0];
	}
	memcpy (sys_view, v, sizeof (v));
}

static void see_point (const double at[3], double out[3])
{
	double v[3];
	int k;
	for (k = 0; k < 3; k++) v[k] = at[k] - sys_centre[k];
	apply (sys_view, v, out);
	out[2] += sys_distance;
}

static void place_bodies ()
{
	int i, k;

	for (i = 0; i < sys.n; i++) locate_body (i);
	place_camera ();
	for (i = 0; i < sys.n; i++) {
		struct Body *b = &sys.body[i];
		struct Shown *w = &sys_at[i];

		see_point (w->at, w->seen);
		w->hidden = 0;
		w->r = w->orbit = 0;
		w->shown = w->seen[2] > 0;
		if (!w->shown) continue;
		w->x = 160 + FOCAL * w->seen[0] / w->seen[2];
		w->y = 84 - FOCAL * w->seen[1] / w->seen[2];
		w->r = FOCAL * body_radius (b) / w->seen[2];
		if (b->parent >= 0) {
			double z = MAX (sys_at[b->parent].seen[2], w->seen[2]);
			w->orbit = FOCAL * (b->kind == KIND_STARPORT ? body_radius (&sys.body[b->parent]) : b->radius) / z;
			/* too close to its parent to be told from it */
			if (w->orbit < 2 && i != sys.focus && i != sys.sel) w->shown = 0;
		}
	}
	for (i = 0; i < sys.n; i++) for (k = 0; k < sys.n; k++) {
		struct Shown *w = &sys_at[i], *big = &sys_at[k];
		if (i == k || !w->shown || big->seen[2] <= 0 || big->r < 2) continue;
		if (sys.body[k].kind >= KIND_STATION) continue;
		if (hypot (w->x - big->x, w->y - big->y) < big->r - 0.5 && w->seen[2] > big->seen[2]) w->hidden = 1;
	}
}

/* what gives light to a body */
static int star_of (int i)
{
	for (; i >= 0; i = sys.body[i].parent) {
		if (sys.body[i].kind >= KIND_STAR && sys.body[i].kind < KIND_STATION) return i;
		/* around several stars: the first */
		if (!sys.body[i].kind) break;
	}
	if (i < 0) i = 0;
	for (; i < sys.n; i++)
		if (sys.body[i].kind >= KIND_STAR && sys.body[i].kind < KIND_STATION) return i;
	return 0;
}

static void put_bodies ()
{
	int i, k;

	for (i = 0; i < sys.n; i++) {
		struct Body *b = &sys.body[i];
		struct Shown *w = &sys_at[i];
		struct Placed p = { b->model, b->seed, b->name, NULL };
		double way[3], len;

		if (!b->kind || b->model >= num_models ()) continue;
		/* a starport is wider than its model says, and may be all around */
		if (w->seen[2] + 3 * body_radius (b) <= 0) continue;
		if (w->seen[2] > 0) {
			if (w->r < 0.4) continue;
			if (w->x + 3*w->r < -20 || w->x - 3*w->r > 340 || w->y + 3*w->r < -20 || w->y - 3*w->r > 190) continue;
		}
		memcpy (p.at, w->seen, sizeof (p.at));
		multiply (sys_view, w->turn, p.turn);
		for (k = 0; k < 3; k++) way[k] = w->at[k] - sys_at[star_of (i)].at[k];
		len = length (way);
		if (len > 0) for (k = 0; k < 3; k++) way[k] /= len;
		else way[2] = 1;
		apply (sys_view, way, p.light);
		put_model (&p);
	}
}

/* is a point of an orbit in front of something big enough to hide it? */
static int in_front (const double p[3])
{
	double x = 160 + FOCAL * p[0] / p[2], y = 84 - FOCAL * p[1] / p[2];
	int i;
	/* not where it goes through the body itself */
	for (i = 0; i < sys.n; i++) {
		struct Shown *w = &sys_at[i];
		double v[3] = { p[0] - w->seen[0], p[1] - w->seen[1], p[2] - w->seen[2] };
		if (length (v) < body_radius (&sys.body[i])) return 0;
	}
	for (i = 0; i < sys.n; i++) {
		struct Shown *w = &sys_at[i];
		if (w->seen[2] > p[2] && w->r > 1 && hypot (x - w->x, y - w->y) < w->r + 2) return 1;
	}
	return 0;
}

static void begin_drawing ()
{
	glViewport (screen_x, screen_y + 32*screen_h/200, screen_w, screen_h - 32*screen_h/200);
	glMatrixMode (GL_PROJECTION);
	glPushMatrix ();
	glLoadIdentity ();
	glOrtho (0, 320, 168, 0, -1, 1);
	glMatrixMode (GL_MODELVIEW);
	glPushMatrix ();
	glLoadIdentity ();
	glDisable (GL_LIGHTING);
	glDisable (GL_TEXTURE_2D);
	glDisable (GL_CULL_FACE);
	glDisable (GL_DEPTH_TEST);
	glEnable (GL_BLEND);
	glBlendFunc (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

static void end_drawing ()
{
	glDisable (GL_BLEND);
	glMatrixMode (GL_PROJECTION);
	glPopMatrix ();
	glMatrixMode (GL_MODELVIEW);
	glPopMatrix ();
}

/* The orbits: all of them before the bodies are painted, and then again what
 * goes in front of these. */
#define ORBIT_STEPS	120
#define ORBIT_FINE	50

static void draw_orbits (int front)
{
	int i, k, n, side;

	glShadeModel (GL_SMOOTH);
	glEnable (GL_LINE_SMOOTH);
	glLineWidth (MAX (1.0f, screen_h / 500.0f));
	for (i = 0; i < sys.n; i++) {
		struct Body *b = &sys.body[i];
		struct Shown *w = &sys_at[i];
		const double step = 2 * M_PI / ORBIT_STEPS, *centre;
		double angle, from, p[3], last[3];

		if (b->parent < 0 || b->kind == KIND_STARPORT || b->radius <= 0) continue;
		if (w->seen[2] > 0 && w->orbit < 2 && i != sys.sel) continue;
		centre = sys_at[b->parent].at;
		angle = orbit_angle (b);
		/* Seen from next to the body, its orbit is a line that goes by:
		 * the closer to it, the shorter the steps. */
		for (side = -1; side <= 1; side += 2) for (n = 0, k = -ORBIT_FINE; k <= ORBIT_STEPS/2; k++, n++) {
			double depth, a[4], c[2][3];
			int m;
			from = k < 1 ? step * pow (0.7, 1-k) : k * step;
			if (k == -ORBIT_FINE) from = 0;
			orbit_point (b, angle + side * from, p);
			for (m = 0; m < 3; m++) p[m] += centre[m];
			see_point (p, c[1]);
			memcpy (c[0], last, sizeof (last));
			memcpy (last, c[1], sizeof (last));
			if (!n) continue;
			/* cut what is behind us */
			depth = sys_distance * 1e-3;
			if (c[0][2] < depth && c[1][2] < depth) continue;
			for (m = 0; m < 2; m++) if (c[m][2] < depth) {
				double t = (depth - c[m][2]) / (c[!m][2] - c[m][2]);
				c[m][0] += t * (c[!m][0] - c[m][0]);
				c[m][1] += t * (c[!m][1] - c[m][1]);
				c[m][2] = depth;
			}
			if (front && !in_front (c[1])) continue;
			for (m = 0; m < 2; m++) {
				/* paler at the back */
				a[m] = (sys_at[b->parent].seen[2] - c[m][2]) / b->radius;
				a[m] = (i == sys.sel ? 0.7 : 0.5) + 0.25 * MAX (-1, MIN (1, a[m]));
			}
			glBegin (GL_LINES);
			for (m = 0; m < 2; m++) {
				if (i == sys.sel) glColor4f (1.0f, 0.65f, 0.15f, a[m]);
				else if (b->kind >= KIND_STATION) glColor4f (0.25f, 0.65f, 0.65f, a[m]);
				else glColor4f (0.35f, 0.5f, 0.8f, a[m]);
				glVertex2d (160 + FOCAL * c[m][0] / c[m][2], 84 - FOCAL * c[m][1] / c[m][2]);
			}
			glEnd ();
		}
	}
	glDisable (GL_LINE_SMOOTH);
	glLineWidth (1);
}

/* Most of the time a body is much less than a pixel: a dot says where it is.
 * Its size means nothing. */
static void draw_dots ()
{
	int i, k;

	for (i = 0; i < sys.n; i++) {
		struct Body *b = &sys.body[i];
		struct Shown *w = &sys_at[i];
		int c = body_colour (b);
		double r = b->kind >= KIND_STATION ? 0.7 : b->kind >= KIND_STAR ? 1.6 : 1.0;

		if (!w->shown || w->hidden || w->r >= r) continue;
		glColor3f ((c >> 8 & 15) / 15.0f, (c >> 4 & 15) / 15.0f, (c & 15) / 15.0f);
		if (!b->kind) {
			/* nothing there, stars go around it */
			glBegin (GL_LINES);
			glVertex2d (w->x-2, w->y); glVertex2d (w->x+2, w->y);
			glVertex2d (w->x, w->y-2); glVertex2d (w->x, w->y+2);
			glEnd ();
			continue;
		}
		glBegin (GL_POLYGON);
		for (k = 0; k < 16; k++) glVertex2d (w->x + r*cos (k*M_PI/8), w->y + r*sin (k*M_PI/8));
		glEnd ();
	}
}

/* once the bodies are painted */
static void draw_in_front ()
{
	struct Shown *w = &sys_at[sys.sel];
	int k;

	begin_drawing ();
	draw_orbits (1);
	draw_dots ();
	if (w->shown && !w->hidden && w->r < 12) {
		double r = MAX (w->r, 1.5) + 1.5;
		glColor3f (1.0f, 0.65f, 0.15f);
		glBegin (GL_LINE_LOOP);
		for (k = 0; k < 32; k++) glVertex2d (w->x + r*cos (k*M_PI/16), w->y + r*sin (k*M_PI/16));
		glEnd ();
	}
	end_drawing ();
}

/* the names, where there is room left */
static void draw_names ()
{
	struct { double x, y, w; } used[MAX_BODIES];
	int n = 0, pass, i, k, side;

	/* the chosen one, the one in the middle, planets, then moons */
	for (pass = 0; pass < 4; pass++) for (i = 0; i < sys.n; i++) {
		struct Body *b = &sys.body[i];
		struct Shown *w = &sys_at[i];
		int rank = i == sys.sel ? 0 : i == sys.focus ? 1 : b->depth <= 1 && b->kind < KIND_STATION ? 2 : 3;
		double x = 0, y, wide, off = MAX (w->r, 1.5) + 2;

		if (!w->shown || w->hidden || rank != pass) continue;
		if (rank > 1 && b->parent >= 0 && w->orbit < 6) continue;
		y = w->y - 4; wide = 5.5 * strlen (b->name);
		if (y < 14 || y > 158) continue;
		/* on its right, else on its left */
		for (side = 0; side < 2; side++) {
			x = side ? w->x - off - wide : w->x + off;
			if (x < 0 || x + wide > 318) continue;
			for (k = 0; k < n; k++)
				if (x < used[k].x + used[k].w && used[k].x < x + wide && fabs (y - used[k].y) < 8) break;
			if (k == n) break;
		}
		if (side == 2) continue;
		used[n].x = x; used[n].y = y; used[n++].w = wide;
		text (x, y, rank == 0 ? ORANGE : b->kind >= KIND_STATION ? CYAN : rank == 3 ? GREY : WHITE, "%s", b->name);
	}
}

/* the calendar of the game: a leap year every four */
static void draw_date ()
{
	static const char *const months = "JanFebMarAprMayJunJulAugSepOctNovDec";
	static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	int d = sys.time >> 32, y = d / 1461 * 4, m, len, minutes = ((sys.time & 0xffffffff) * 1440) >> 32;
	double speed = sys_speeds[sys.speed];

	for (d %= 1461; d >= (len = y % 4 ? 365 : 366); d -= len) y++;
	for (m = 0; d >= (len = days[m] + (m == 1 && y % 4 == 0)); m++) d -= len;
	text (225, 3, sys.running ? CYAN : GREY, "%02d:%02d %d %.3s %d", minutes/60, minutes%60, d+1, months + 3*m, y);
	if (sys.running && speed < 1) text (225, 12, GREY, "%.0f hours/s", speed * 24);
	else if (sys.running) text (225, 12, GREY, "%.0f days/s", speed);
}

static void write_distance (char *out, int size, double mm)
{
	if (mm > AU/20) snprintf (out, size, "%.2f AU", mm / AU);
	else if (mm > 1e7) snprintf (out, size, "%.0f km", mm / 1e6);
	else snprintf (out, size, "%.0f m", mm / 1e3);
}

static void draw_orbit_facts (const struct Body *b)
{
	char far[40], time[40];

	if (b->kind == KIND_STARPORT) {
		if (b->parent >= 0) text (4, 189, GREY, "On %s", sys.body[b->parent].name);
		return;
	}
	if (b->parent < 0 || b->radius <= 0) return;
	write_distance (far, sizeof (far), b->radius);
	if (b->period > 2 * 365.25 * 86400) snprintf (time, sizeof (time), "%.1f years", b->period / (365.25 * 86400));
	else if (b->period > 2 * 86400) snprintf (time, sizeof (time), "%.1f days", b->period / 86400);
	else snprintf (time, sizeof (time), "%.1f hours", b->period / 3600);
	text (4, 189, GREY, "%s from %s, orbit in %s", far, sys.body[b->parent].name, time);
}

static void draw_system ()
{
	int i, picture = !sys.list && !help, renderer = use_renderer, limit = debug_prim_limit;

	if (sys.sel < sys.top) sys.top = sys.sel;
	if (sys.sel >= sys.top + SYS_LINES) sys.top = sys.sel - SYS_LINES + 1;

	/* the original renderer would paint over the orbits */
	if (picture && use_renderer == R_OLD) use_renderer = R_GL;
	debug_prim_limit = -1;
	begin_frame ();
	if (picture) {
		place_bodies ();
		put_bodies ();
	}
	begin_text ();
	if (use_renderer == R_OLD) memset (LOGSCREEN2, 255, 320*200);
	if (help) draw_help (system_help);
	else if (picture) {
		glClearColor (0, 0, 0.06f, 0);
		glClear (GL_COLOR_BUFFER_BIT);
		begin_drawing ();
		draw_orbits (0);
		end_drawing ();
		draw_names ();
		draw_date ();
	} else for (i = sys.top; i < sys.n && i < sys.top + SYS_LINES; i++) {
		struct Body *b = &sys.body[i];
		int y = 16 + 10*(i - sys.top);
		text (4 + 8*b->depth, y, i == sys.sel ? ORANGE : WHITE, "%s", b->name);
		text (130, y, i == sys.sel ? ORANGE : GREY, "%s", kind_name (b->kind));
	}
	if (sys.focus && picture) text (4, 3, GREEN, "%s: %s", sys.name, sys.body[sys.focus].name);
	else text (4, 3, GREEN, "%s", sys.name);
	if (picture) {
		char far[40];
		write_distance (far, sizeof (far), sys_distance);
		text (4, 12, GREY, "From %s", far);
	}
	if (sys.n) {
		struct Body *b = &sys.body[sys.sel];
		text (4, 171, GREEN, "%s", b->name);
		text (4, 180, WHITE, "%s", kind_name (b->kind));
		if (sys.list) text (4, 189, GREY, "Model %d, seed %08x", b->model, b->seed);
		else draw_orbit_facts (b);
		if (b->kind) text (200, 171, WHITE, "%d degrees C", b->temperature - 273);
	}
	text (282, 189, GREY, "H: help");
	end_frame ();
	use_renderer = renderer;
	debug_prim_limit = limit;
}

static void choose_body (int px, int py)
{
	double best = 64.0;
	int i;
	for (i = 0; i < sys.n; i++) {
		struct Shown *w = &sys_at[i];
		/* anywhere on it if it is big, but what is in front comes first */
		double d = hypot (w->x - px, w->y - py);
		if (!w->shown || w->hidden) continue;
		d = d < w->r ? 7 : d - w->r;
		if (d*d >= best) continue;
		best = d*d;
		sys.sel = i;
	}
}

static double closest (int i)
{
	/* starports are all around their middle */
	return body_radius (&sys.body[i]) * (sys.body[i].kind == KIND_STARPORT ? 0.1 : 1.05) + 1;
}

static void zoom_system (double by)
{
	sys.left_at = 0;
	sys.distance = MAX (closest (sys.focus), MIN (1e18, sys.distance / by));
}

/* fly to another body, or away from this one */
static void go_to (int i, double distance)
{
	int k;

	place_bodies ();
	for (k = 0; k < 3; k++) sys.from_centre[k] = sys_centre[k] - sys_at[i].at[k];
	memcpy (sys.from_view, sys_view, sizeof (sys_view));
	sys.from_distance = sys_distance;
	sys.left_at = MAX (1, SDL_GetTicks ());
	sys.focus = i;
	sys.distance = distance;
	if (sys.body[i].kind == KIND_STARPORT) sys.tilt = 0.35f;
}

static void step_back ()
{
	int parent = sys.body[sys.focus].parent;
	if (sys.distance < 0.9 * wide_distance (sys.focus)) go_to (sys.focus, wide_distance (sys.focus));
	else if (parent >= 0) {
		sys.sel = sys.focus;
		go_to (parent, sys.body[sys.focus].kind == KIND_STARPORT ? near_distance (parent) : wide_distance (parent));
	}
}

/* ---- pictures -------------------------------------------------------- */

static const char *shot_name;
static int shot_wanted;
static char message[300];

static void save_shot ()
{
	SDL_Surface *s;
	int y;

	shot_wanted = 0;
	s = SDL_CreateRGBSurfaceWithFormat (0, screen_w, screen_h, 24, SDL_PIXELFORMAT_RGB24);
	if (!s) return;
	glPixelStorei (GL_PACK_ALIGNMENT, 1);
	for (y = 0; y < screen_h; y++)
		glReadPixels (screen_x, screen_y + screen_h-1-y, screen_w, 1, GL_RGB, GL_UNSIGNED_BYTE,
				(char *) s->pixels + y * s->pitch);
	if (SDL_SaveBMP (s, shot_name) < 0) fprintf (stderr, "%s: %s\n", shot_name, SDL_GetError ());
	else printf ("Saved %s\n", shot_name);
	SDL_FreeSurface (s);
}

static void next_shot ()
{
	int i;
	FILE *f;
	for (i = 1; i < 1000; i++) {
		snprintf (message, sizeof (message), "explorer%03d.bmp", i);
		if (!(f = fopen (message, "rb"))) break;
		fclose (f);
	}
	shot_name = message;
	shot_wanted = 1;
}

/* ---- main ------------------------------------------------------------ */

enum { GALAXY_VIEW, SYSTEM_VIEW, OBJECT_VIEW };
static int view = GALAXY_VIEW, from_view = GALAXY_VIEW;

/* called by the renderer, with the picture ready */
static void finish_picture ()
{
	if (view == SYSTEM_VIEW && !sys.list && !help) draw_in_front ();
	if (shot_wanted) save_shot ();
}

static void draw ()
{
	switch (view) {
	case GALAXY_VIEW: draw_map (); break;
	case SYSTEM_VIEW: draw_system (); break;
	default: draw_object ();
	}
}

static void open_system ()
{
	if (map.sel >= sector_stars (map.sel_x, map.sel_y, NULL)) return;
	load_system (map.sel_x, map.sel_y, map.sel);
	sys.left_at = 0;
	if (!sys.n) return;
	sys.distance = wide_distance (0);
	view = SYSTEM_VIEW;
}

static void open_body ()
{
	struct Body *b = &sys.body[sys.sel];
	if (!b->model || b->model >= num_models ()) return;
	show_model (b->model);
	obj.seed = b->seed;
	snprintf (obj.name, sizeof (obj.name), "%s", b->name);
	from_view = view;
	view = OBJECT_VIEW;
}

static void zoom_map (double by, double px, double py)
{
	double gx = map.x + (px - 160) / map.scale, gy = map.y - (py - 84) / map.scale;
	map.scale = MAX (0.018, MIN (160.0, map.scale * by));
	map.x = gx - (px - 160) / map.scale;
	map.y = gy + (py - 84) / map.scale;
}

static void zoom_object (double by)
{
	obj.distance = MAX (1.0005, MIN (5000.0, 1.0 + (obj.distance - 1.0) * by));
}

static void step_prims (int by)
{
	if (debug_prim_limit < 0) debug_prim_limit = debug_prim_count;
	debug_prim_limit = MAX (0, debug_prim_limit + by);
	if (by > 0 && debug_prim_count < debug_prim_limit - by) debug_prim_limit = debug_prim_count;
}

static void map_key (SDL_Keysym *k)
{
	double step = 40.0 / map.scale;

	if (map.typing) {
		int n = strlen (map.find);
		if (k->sym == SDLK_ESCAPE) map.typing = 0;
		else if (k->sym == SDLK_BACKSPACE && n) map.find[n-1] = 0;
		else if (k->sym == SDLK_RETURN && n) {
			map.typing = 0;
			map.message = find_star (map.find) ? NULL : "Not found around here";
		} else if (k->sym >= ' ' && k->sym < 127 && n < (int) sizeof (map.find) - 1) {
			map.find[n] = k->sym;
			map.find[n+1] = 0;
		}
		return;
	}
	map.message = NULL;
	switch (k->sym) {
	case SDLK_LEFT: map.x -= step; break;
	case SDLK_RIGHT: map.x += step; break;
	case SDLK_UP: map.y += step; break;
	case SDLK_DOWN: map.y -= step; break;
	case SDLK_PLUS: case SDLK_EQUALS: case SDLK_KP_PLUS: zoom_map (1.5, 160, 84); break;
	case SDLK_MINUS: case SDLK_KP_MINUS: zoom_map (1/1.5, 160, 84); break;
	case SDLK_HOME: map.x = map.sel_x = SOL_X; map.y = map.sel_y = SOL_Y; map.sel = 0; map.scale = 24; break;
	case SDLK_f: map.typing = 1; break;
	case SDLK_RETURN: open_system (); break;
	case SDLK_TAB: from_view = view; view = OBJECT_VIEW; break;
	case SDLK_ESCAPE: help = 0; break;
	}
}

static void object_key (SDL_Keysym *k)
{
	int shift = k->mod & KMOD_SHIFT;

	switch (k->sym) {
	case SDLK_LEFT: show_model (obj.model - 1); break;
	case SDLK_RIGHT: show_model (obj.model + 1); break;
	case SDLK_UP: obj.var = (obj.var + NUM_VARS-1) % NUM_VARS; break;
	case SDLK_DOWN: obj.var = (obj.var + 1) % NUM_VARS; break;
	case SDLK_c: obj.vars[obj.var] -= shift ? 256 : 1; break;
	case SDLK_v: obj.vars[obj.var] += shift ? 256 : 1; break;
	case SDLK_PLUS: case SDLK_EQUALS: case SDLK_KP_PLUS: zoom_object (1/1.2); break;
	case SDLK_MINUS: case SDLK_KP_MINUS: zoom_object (1.2); break;
	case SDLK_b: step_prims (shift ? -10 : -1); break;
	case SDLK_n: step_prims (shift ? 10 : 1); break;
	case SDLK_a: debug_prim_limit = -1; break;
	case SDLK_SPACE: obj.spin = !obj.spin; break;
	case SDLK_s: obj.seed = rol32 (obj.seed, 7) * 0x9e3779b1u + 1; break;
	case SDLK_r: use_renderer = use_renderer == R_GL ? R_OLD : use_renderer == R_OLD ? R_GLWIRE : R_GL; break;
	case SDLK_BACKSPACE: reset_object (); break;
	case SDLK_TAB: view = GALAXY_VIEW; break;
	case SDLK_ESCAPE: if (help) help = 0; else view = from_view; break;
	}
}

static void system_key (SDL_Keysym *k)
{
	switch (k->sym) {
	case SDLK_UP: if (sys.sel) sys.sel--; break;
	case SDLK_DOWN: if (sys.sel < sys.n-1) sys.sel++; break;
	case SDLK_PAGEUP: sys.sel = MAX (0, sys.sel - SYS_LINES); break;
	case SDLK_PAGEDOWN: sys.sel = MIN (sys.n-1, sys.sel + SYS_LINES); break;
	case SDLK_RIGHT: go_to (sys.sel, sys.body[sys.sel].kind ? near_distance (sys.sel) : wide_distance (sys.sel)); break;
	case SDLK_LEFT: step_back (); break;
	case SDLK_PLUS: case SDLK_EQUALS: case SDLK_KP_PLUS: zoom_system (1.3); break;
	case SDLK_MINUS: case SDLK_KP_MINUS: zoom_system (1/1.3); break;
	case SDLK_SPACE: sys.running = !sys.running; break;
	case SDLK_c: sys.speed = MAX (0, sys.speed - 1); break;
	case SDLK_v: sys.speed = MIN (NUM_SPEEDS - 1, sys.speed + 1); break;
	case SDLK_l: sys.list = !sys.list; break;
	case SDLK_BACKSPACE: reset_system_view (); break;
	case SDLK_RETURN: open_body (); break;
	case SDLK_TAB: view = GALAXY_VIEW; break;
	case SDLK_ESCAPE: if (help) help = 0; else view = GALAXY_VIEW; break;
	}
}

/* returns FALSE to quit */
static BOOL handle_event (SDL_Event *e)
{
	/* mouse positions on the 320x200 screen */
	static int moved;
	int x, y;

	switch (e->type) {
	case SDL_QUIT:
		return FALSE;
	case SDL_WINDOWEVENT:
		if (e->window.event == SDL_WINDOWEVENT_SIZE_CHANGED) Screen_Resize (e->window.data1, e->window.data2);
		break;
	case SDL_KEYDOWN:
		if (e->key.keysym.mod & KMOD_CTRL && e->key.keysym.sym == SDLK_q) return FALSE;
		if (e->key.keysym.sym == SDLK_F11) { if (!e->key.repeat) Screen_ToggleFullScreen (); break; }
		if (!(view == GALAXY_VIEW && map.typing)) {
			if (e->key.keysym.sym == SDLK_h) { help = !help; break; }
			if (e->key.keysym.sym == SDLK_p) { next_shot (); break; }
		}
		if (view == GALAXY_VIEW) map_key (&e->key.keysym);
		else if (view == SYSTEM_VIEW) system_key (&e->key.keysym);
		else object_key (&e->key.keysym);
		break;
	case SDL_MOUSEMOTION:
		if (abs (e->motion.xrel) + abs (e->motion.yrel) > 0 && e->motion.state) moved++;
		if (view == GALAXY_VIEW && e->motion.state) {
			map.x -= e->motion.xrel * 320.0 / screen_w / map.scale;
			map.y += e->motion.yrel * 200.0 / screen_h / map.scale;
		} else if (view == SYSTEM_VIEW && e->motion.state) {
			sys.yaw += e->motion.xrel * 3.0f / screen_h;
			sys.tilt = MAX (sys.body[sys.focus].kind == KIND_STARPORT ? 0.02f : -1.5708f,
					MIN (1.5708f, sys.tilt + e->motion.yrel * 3.0f / screen_h));
		} else if (view == OBJECT_VIEW && e->motion.state & SDL_BUTTON_LMASK) {
			obj.yaw -= e->motion.xrel * 3.0f / screen_h;
			obj.pitch = MAX (-1.57f, MIN (1.57f, obj.pitch - e->motion.yrel * 3.0f / screen_h));
		} else if (view == OBJECT_VIEW && e->motion.state) {
			obj.sun_yaw += e->motion.xrel * 3.0f / screen_h;
			obj.sun_pitch = MAX (-1.57f, MIN (1.57f, obj.sun_pitch - e->motion.yrel * 3.0f / screen_h));
		}
		break;
	case SDL_MOUSEBUTTONDOWN:
		moved = 0;
		break;
	case SDL_MOUSEBUTTONUP:
		x = (e->button.x - screen_x) * 320 / screen_w;
		y = (e->button.y - screen_y) * 200 / screen_h;
		if (e->button.button != SDL_BUTTON_LEFT || moved > 2) break;
		if (view == GALAXY_VIEW) {
			choose_star (x, y);
			if (e->button.clicks == 2) open_system ();
		} else if (view == SYSTEM_VIEW && !sys.list) {
			if (y >= 168 || help) break;
			choose_body (x, y);
			if (e->button.clicks == 2) go_to (sys.sel, near_distance (sys.sel));
		} else if (view == SYSTEM_VIEW && y >= 16 && y < 16 + 10*SYS_LINES) {
			int i = sys.top + (y - 16) / 10;
			if (i < sys.n) sys.sel = i;
			if (i < sys.n && e->button.clicks == 2) open_body ();
		}
		break;
	case SDL_MOUSEWHEEL:
		SDL_GetMouseState (&x, &y);
		if (view == GALAXY_VIEW) zoom_map (pow (1.2, e->wheel.y),
				(x - screen_x) * 320.0 / screen_w, (y - screen_y) * 200.0 / screen_h);
		else if (view == SYSTEM_VIEW && !sys.list) zoom_system (pow (1.3, e->wheel.y));
		else if (view == SYSTEM_VIEW) sys.sel = MAX (0, MIN (sys.n-1, sys.sel - e->wheel.y));
		else zoom_object (pow (1.1, -e->wheel.y));
		break;
	}
	return TRUE;
}

static void list_sector (int x, int y)
{
	struct Star st[MAX_STARS];
	char name[32];
	int i, n = sector_stars (SOL_X + x, SOL_Y + y, st);

	for (i = 0; i < n; i++) {
		get_name (SOL_X + x, SOL_Y + y, i, name);
		printf ("%d,%d,%d\t%-20s\t%8.2f ly\t%s%s\n", x, y, i, name,
				distance_from_sun (SOL_X + x, SOL_Y + y, &st[i]),
				kind_name (star_kind (st[i].type)), st[i].multiple ? ", multiple" : "");
	}
}

static void list_system (int x, int y, int i)
{
	int k;
	load_system (SOL_X + x, SOL_Y + y, i);
	for (k = 0; k < sys.n; k++) {
		struct Body *b = &sys.body[k];
		printf ("%*s%-*s\t%4d C\tmodel %d\tseed %08x\t%s\n", 2*b->depth, "", 28 - 2*b->depth, b->name,
				b->temperature - 273, b->model, b->seed, kind_name (b->kind));
	}
}

static void list_models ()
{
	int i;
	for (i = 0; i < num_models (); i++)
		printf ("%3d ($%02x)\t%3d vertices\tradius %-12.0f\t%s\n", i, 2*i,
				(u16) model_word (i, 2) / 32, model_radius (i), model_name (i));
}

static void usage ()
{
	printf ("Usage: explorer [options]\n"
		"Look at the galaxy, the star systems and the 3D models of Frontier.\n"
		"Press H once started for the keys.\n\n"
		"  --star NAME        start from this star system\n"
		"  --system X,Y,N     look at the Nth system of sector X,Y (0,0,0 is the Sun)\n"
		"  --goto NAME        then go to this planet, moon or station of it\n"
		"  --model N          look at a 3D model\n"
		"  --size W H         size of the window\n"
		"  --renderer R       gl, wire or old\n"
		"Without a window:\n"
		"  --list X,Y         list the systems of a sector\n"
		"  --bodies X,Y,N     list the planets, moons and stations of a system\n"
		"  --models           list the 3D models\n"
		"To test the renderer:\n"
		"  --angle YAW PITCH, --sun YAW PITCH   in degrees\n"
		"  --distance D       in radiuses of the model\n"
		"  --seed HEX, --var N VALUE, --prims N\n"
		"  --shot FILE.bmp    save a picture and quit\n");
}

int main (int argc, char *argv[])
{
	int i, x = 0, y = 0, n = 0, shot = 0;
	const char *a, *v, *w;
	Uint32 last = 0;

	main_thread = pthread_self ();
	Paths_Init (argv[0]);
	screen_w = 960;
	screen_h = 600;

	for (i = 1; i < argc; i++) if (!strcmp (argv[i], "--help") || !strcmp (argv[i], "-h")) {
		usage ();
		return 0;
	} else if (!strcmp (argv[i], "--size") && i+2 < argc) {
		screen_w = MAX (320, atoi (argv[i+1]));
		screen_h = MAX (200, atoi (argv[i+2]));
	}

	/* the lists need no window, but the 68k code expects a screen */
	for (i = 1; i < argc; i++)
		if (!strcmp (argv[i], "--list") || !strcmp (argv[i], "--bodies") || !strcmp (argv[i], "--models")) n = 1;
	if (SDL_Init (n ? 0 : SDL_INIT_VIDEO) < 0) {
		fprintf (stderr, "Could not initialize the SDL library: %s\n", SDL_GetError ());
		return 1;
	}
	if (!n) Screen_Init ();
	if (!n) SDL_StopTextInput ();
	boot ();
	show_model (26);
	reset_system_view ();
	before_swap = finish_picture;

	for (i = 1; i < argc; i++) {
		a = argv[i];
		v = i+1 < argc ? argv[i+1] : "";
		w = i+2 < argc ? argv[i+2] : "";
		n = 0;
		if (!strcmp (a, "--models")) { list_models (); return 0; }
		else if (!strcmp (a, "--list")) {
			if (sscanf (v, "%d,%d", &x, &y) != 2) { usage (); return 1; }
			list_sector (x, y);
			return 0;
		} else if (!strcmp (a, "--bodies") || !strcmp (a, "--system")) {
			if (sscanf (v, "%d,%d,%d", &x, &y, &n) != 3 || n < 0 ||
					n >= sector_stars (SOL_X + x, SOL_Y + y, NULL)) {
				fprintf (stderr, "No such system: %s\n", v);
				return 1;
			}
			if (!strcmp (a, "--bodies")) { list_system (x, y, n); return 0; }
			map.x = map.sel_x = SOL_X + x;
			map.y = map.sel_y = SOL_Y + y;
			map.sel = n;
			open_system ();
			i++;
		} else if (!strcmp (a, "--star")) {
			if (!find_star (v)) { fprintf (stderr, "No star called %s around the Sun\n", v); return 1; }
			i++;
		}
		else if (!strcmp (a, "--goto")) {
			for (n = 0; n < sys.n && SDL_strcasecmp (sys.body[n].name, v); n++);
			if (n == sys.n) { fprintf (stderr, "No %s in this system\n", v); return 1; }
			sys.sel = n;
			go_to (n, near_distance (n));
			sys.left_at = 0;
			i++;
		}
		else if (!strcmp (a, "--size")) i += 2;
		else if (!strcmp (a, "--model")) { show_model (atoi (v)); view = OBJECT_VIEW; i++; }
		else if (!strcmp (a, "--renderer")) {
			use_renderer = !strcmp (v, "old") ? R_OLD : !strcmp (v, "wire") ? R_GLWIRE : R_GL;
			i++;
		}
		else if (!strcmp (a, "--angle")) { obj.yaw = atof (v)*M_PI/180; obj.pitch = atof (w)*M_PI/180; sys.yaw = obj.yaw; sys.tilt = obj.pitch; i += 2; }
		else if (!strcmp (a, "--sun")) { obj.sun_yaw = atof (v)*M_PI/180; obj.sun_pitch = atof (w)*M_PI/180; i += 2; }
		else if (!strcmp (a, "--distance")) { obj.distance = MAX (1.0005, atof (v)); sys.distance = MAX (1, body_radius (&sys.body[sys.focus])) * obj.distance; i++; }
		else if (!strcmp (a, "--scale")) { map.scale = atof (v); i++; }
		else if (!strcmp (a, "--seed")) { obj.seed = strtoul (v, NULL, 16); i++; }
		else if (!strcmp (a, "--var")) { obj.vars[atoi (v) & (NUM_VARS-1)] = strtol (w, NULL, 0); i += 2; }
		else if (!strcmp (a, "--prims")) { debug_prim_limit = atoi (v); i++; }
		else if (!strcmp (a, "--shot")) { shot_name = v; shot = 1; i++; }
		else { fprintf (stderr, "Illegal parameter: %s\n", a); usage (); return 1; }
	}

	/* the first picture is cleared with the colours of the intro, and shows
	 * counts of the one before */
	draw ();
	if (shot) {
		draw ();
		shot_wanted = 1;
		draw ();
		/* Not SDL_Quit: Mesa's software renderer sometimes hangs when
		 * closed so soon, and this is made to be run from scripts. */
		fflush (NULL);
		_exit (0);
	}

	for (;;) {
		Uint32 start = SDL_GetTicks (), took;
		SDL_Event e;
		while (SDL_PollEvent (&e)) if (!handle_event (&e)) {
			SDL_Quit ();
			return 0;
		}
		if (view == OBJECT_VIEW && obj.spin) obj.yaw += 0.02f;
		if (view == SYSTEM_VIEW && sys.running)
			sys.time += (start - last) / 1000.0 * sys_speeds[sys.speed] * 4294967296.0;
		last = start;
		draw ();
		took = SDL_GetTicks () - start;
		if (took < 20) SDL_Delay (20 - took);
	}
}
