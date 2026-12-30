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

/* Put the object in the 3D view, with the routine that shows everything in
 * flight: L390f2, given the object in a6 and who looks at it in a3. */
static void put_object ()
{
	/* the colours light adds to a surface, from facing the sun to away */
	static const u16 tints[8] = { 0x777, 0x777, 0x666, 0x555, 0x444, 0x333, 0x222, 0x111 };
	float cy = cosf (obj.yaw), sy = sinf (obj.yaw), cp = cosf (obj.pitch), sp = sinf (obj.pitch);
	/* where the axes of the model go in the view: x right, y up, z ahead */
	float m[3][3] = { { cy, sy*sp, sy*cp }, { 0, cp, -sp }, { -sy, cy*sp, cy*cp } };
	int i, j, viewer = A(7) - OBJ_SIZE, o = viewer - OBJ_SIZE;

	for (i = 0; i < OBJ_SIZE; i++) {
		int b = rdbyte (__DL787da + i);
		wrbyte (o + i, b);
		wrbyte (viewer + i, b);
	}
	for (i = 0; i < NUM_VARS; i++) wrword (o + OBJ_VARS + 2*i, obj.vars[i]);
	for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) {
		wrword (o + 6*i + 2*j, (int) (m[i][j] * 32512.0f));
		wrword (viewer + 6*i + 2*j, i == j ? 32512 : 0);
	}
	/* 64 bit positions, low halves first; both relative to the same thing */
	for (i = 0; i < 3; i++) {
		wr64 (viewer + 44 + 4*i, viewer + 56 + 4*i, 0);
		wr64 (o + 44 + 4*i, o + 56 + 4*i, i == 2 ? model_radius (obj.model) * obj.distance : 0);
	}
	for (i = 0; i < 2; i++) {
		int p = i ? viewer : o;
		wrbyte (p + 68, 1);
		wrbyte (p + 69, 0);
		wrword (p + 88, 0);
		wrbyte (p + 93, 2 + i);
	}
	wrword (o + 90, 2*obj.model);
	wrlong (o + 118, obj.seed);

	/* the way the light goes */
	wrword (__DL60e2_lighting_vector, (int) (-32512.0f * sinf (obj.sun_yaw) * cosf (obj.sun_pitch)));
	wrword (__DL60e2_lighting_vector + 2, (int) (-32512.0f * sinf (obj.sun_pitch)));
	wrword (__DL60e2_lighting_vector + 4, (int) (32512.0f * cosf (obj.sun_yaw) * cosf (obj.sun_pitch)));
	for (i = 0; i < 8; i++) wrword (__DL60f6_light_tint_table + 2*i, tints[i]);

	/* what a part lacks is then the same every time: nothing */
	memset (m68kram + o - STACK_USED, 0, STACK_USED);
	A(7) = o;
	A(3) = viewer;
	call68k_with_a6 (__DL390f2, o);
	A(7) = stack_top;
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
	double radius;		/* of the orbit, in astronomical units */
};

static struct {
	struct Body body[MAX_BODIES+1];
	int n, sel, top;
	char name[32];
} sys;

/* have the game work out a system (L4b31e does the same) */
static void load_system (int x, int y, int i)
{
	int buf, k, o;

	sys.n = sys.sel = sys.top = 0;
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
		b->depth = b->parent >= 0 && b->parent < sys.n ? sys.body[b->parent].depth + 1 : 0;
		sys.n++;
	}
}

static const char *const system_help[] = {
	"Up Down", "choose a body",
	"Enter", "look at it (or double click)",
	"Esc, Tab", "galaxy",
	"P", "save a picture",
	NULL
};

#define SYS_LINES	15

static void draw_system ()
{
	int i;

	if (sys.sel < sys.top) sys.top = sys.sel;
	if (sys.sel >= sys.top + SYS_LINES) sys.top = sys.sel - SYS_LINES + 1;

	begin_frame ();
	begin_text ();
	if (use_renderer == R_OLD) memset (LOGSCREEN2, 255, 320*200);
	text (4, 3, GREEN, "%s", sys.name);
	if (help) draw_help (system_help);
	else for (i = sys.top; i < sys.n && i < sys.top + SYS_LINES; i++) {
		struct Body *b = &sys.body[i];
		int y = 16 + 10*(i - sys.top);
		text (4 + 8*b->depth, y, i == sys.sel ? ORANGE : WHITE, "%s", b->name);
		text (130, y, i == sys.sel ? ORANGE : GREY, "%s", kind_name (b->kind));
	}
	if (sys.n) {
		struct Body *b = &sys.body[sys.sel];
		text (4, 171, GREEN, "%s", b->name);
		text (4, 180, WHITE, "%s", kind_name (b->kind));
		text (4, 189, GREY, "Model %d, seed %08x", b->model, b->seed);
		if (b->kind) text (200, 171, WHITE, "%d degrees C", b->temperature - 273);
	}
	text (250, 189, GREY, "H: help");
	end_frame ();
}

/* ---- pictures -------------------------------------------------------- */

static const char *shot_name;
static char message[300];

static void save_shot ()
{
	SDL_Surface *s;
	int y;

	before_swap = NULL;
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
	before_swap = save_shot;
}

/* ---- main ------------------------------------------------------------ */

enum { GALAXY_VIEW, SYSTEM_VIEW, OBJECT_VIEW };
static int view = GALAXY_VIEW, from_view = GALAXY_VIEW;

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
	if (sys.n) view = SYSTEM_VIEW;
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
		else if (!strcmp (a, "--size")) i += 2;
		else if (!strcmp (a, "--model")) { show_model (atoi (v)); view = OBJECT_VIEW; i++; }
		else if (!strcmp (a, "--renderer")) {
			use_renderer = !strcmp (v, "old") ? R_OLD : !strcmp (v, "wire") ? R_GLWIRE : R_GL;
			i++;
		}
		else if (!strcmp (a, "--angle")) { obj.yaw = atof (v)*M_PI/180; obj.pitch = atof (w)*M_PI/180; i += 2; }
		else if (!strcmp (a, "--sun")) { obj.sun_yaw = atof (v)*M_PI/180; obj.sun_pitch = atof (w)*M_PI/180; i += 2; }
		else if (!strcmp (a, "--distance")) { obj.distance = MAX (1.0005, atof (v)); i++; }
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
		before_swap = save_shot;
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
		draw ();
		took = SDL_GetTicks () - start;
		if (took < 20) SDL_Delay (20 - took);
	}
}
