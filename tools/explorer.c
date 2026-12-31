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
	/* the orbit, a circle around the parent: radius in millimetres, period
	 * in seconds, where it is at time 0 and how much it leans (65536 for a
	 * whole turn). Not for starports, which are on the ground. */
	double radius, period;
	int phase, lean;
	u32 speed;		/* turns a day, times 2^29 */
};

static struct {
	struct Body body[MAX_BODIES+1];
	int n, sel, top;
	char name[32];
	int list;		/* names rather than a picture */
	int focus;		/* the body in the middle */
	int real_scale;
	double zoom;
	float yaw, tilt;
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
	sys.zoom = 1;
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
		b->depth = b->parent >= 0 && b->parent < sys.n ? sys.body[b->parent].depth + 1 : 0;
		sys.n++;
	}
}

static const char *const system_help[] = {
	"Drag", "turn around",
	"Wheel, + -", "zoom",
	"Click, Up Down", "choose a body",
	"Right Left", "to its moons, back",
	"Enter", "look at it (or double click)",
	"Space", "let time go by, or stop it",
	"C V", "slower, faster",
	"S", "real distances, or closed up",
	"L", "list, or picture",
	"Backspace", "back to 3200",
	"P", "save a picture",
	"Esc, Tab", "galaxy",
	NULL
};

#define SYS_LINES	15
#define AU		1.495979e14	/* mm */

static const int sys_speeds[] = { 1, 5, 20, 100, 500, 2500 };	/* days a second */
#define NUM_SPEEDS	((int) (sizeof (sys_speeds) / sizeof (sys_speeds[0])))

static void reset_system_view ()
{
	sys.time = START_TIME;
	sys.running = 0;
	sys.speed = 2;
	sys.yaw = 0;
	sys.tilt = 0.9f;
	sys.zoom = 1;
}

/* how it is shown: colour, and radius on the 320x200 screen */
static void body_look (const struct Body *b, int *rgb, double *size)
{
	static const struct { int rgb; double size; } looks[KIND_STAR/2] = {
		{ 0x555, 0 }, { 0x987, 1.0 }, { 0x999, 1.5 }, { 0xa98, 1.7 },
		{ 0xb85, 2.0 }, { 0xe72, 1.8 }, { 0xca6, 2.2 }, { 0xc95, 2.2 },
		{ 0x9bb, 2.2 }, { 0xc63, 2.0 }, { 0x49e, 2.4 }, { 0x5b7, 2.4 },
		{ 0xdc8, 2.4 }, { 0x7bd, 3.2 }, { 0xda7, 3.6 }, { 0xc97, 4.0 },
		{ 0xb86, 4.4 }, { 0x844, 4.4 }
	};
	if (b->kind >= KIND_STATION) { *rgb = 0x6df; *size = 0.9; }
	else if (b->kind >= KIND_STAR) {
		*rgb = star_colour (b->kind - KIND_STAR);
		*size = b->kind == 0x32 ? 3.5 : b->kind == 0x34 || b->kind == 0x36 ||
			b->kind == 0x3a || b->kind == 0x3c ? 9 : 6;
	} else {
		*rgb = looks[b->kind/2].rgb;
		*size = looks[b->kind/2].size;
	}
}

/* what a starport is on, or the body itself */
static int in_space (int i)
{
	return sys.body[i].kind == KIND_STARPORT && sys.body[i].parent >= 0 ? sys.body[i].parent : i;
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

/* What draw_system_picture worked out: position on the screen, the third
 * being the depth. Shown only if it can be told from its parent. */
static struct Shown {
	double x[3], orbit;
	int shown;
} sys_at[MAX_BODIES+1];

/* a direction of the system, as seen: x and y on the screen, y down */
static void sys_turn (const double v[3], double out[3])
{
	double c = cos (sys.yaw), s = sin (sys.yaw), z = v[2]*c - v[0]*s;
	out[0] = v[0]*c + v[2]*s;
	out[1] = -v[1]*cos (sys.tilt) - z*sin (sys.tilt);
	out[2] = v[1]*sin (sys.tilt) - z*cos (sys.tilt);
}

/* where a body is, a turn being 2 pi (L37b9a, from L459c0) */
static void orbit_point (const struct Body *b, double angle, double out[3])
{
	double lean = b->lean * M_PI / 32768.0, v[3];
	v[0] = -cos (lean) * sin (angle);
	v[1] = sin (lean) * sin (angle);
	v[2] = cos (angle);
	sys_turn (v, out);
}

static double orbit_angle (const struct Body *b)
{
	/* (time * speed * 8) >> 32, but 64 bits are not enough for that */
	u32 days = sys.time >> 32, part = sys.time;
	u32 a = days * b->speed * 8 + (u32) ((unsigned long long) part * b->speed >> 29);
	return (a + ((u32) b->phase << 16)) * (2 * M_PI / 4294967296.0);
}

static void place_bodies ()
{
	double widest = widest_orbit (sys.focus), px, p[3];
	int i, k, rgb;

	for (i = 0; i < sys.n; i++) {
		struct Body *b = &sys.body[i];
		struct Shown *at = &sys_at[i], *from;
		double size;

		at->shown = i == sys.focus;
		at->orbit = 0;
		if (at->shown) { at->x[0] = 160; at->x[1] = 84; at->x[2] = 0; }
		if (i <= sys.focus || b->parent < 0 || b->kind == KIND_STARPORT || widest <= 0) continue;
		from = &sys_at[b->parent];
		if (!from->shown) continue;
		/* Closed up, the planets near the Sun can be seen together with
		 * the far ones, a hundred times further. */
		px = b->radius / widest;
		if (!sys.real_scale) px = pow (px, 0.4);
		at->orbit = px *= 76.0 * sys.zoom;
		body_look (&sys.body[b->parent], &rgb, &size);
		if (px < (b->parent == sys.focus ? 1.0 : size + 1.0)) continue;
		at->shown = 1;
		orbit_point (b, orbit_angle (b), p);
		for (k = 0; k < 3; k++) at->x[k] = from->x[k] + px * p[k];
	}
}

/* a ball lit from (lx, ly), or a star if there is nowhere it comes from */
static void draw_ball (double x, double y, double r, int rgb, double lx, double ly)
{
	float c[3] = { (rgb >> 8 & 15) / 15.0f, (rgb >> 4 & 15) / 15.0f, (rgb & 15) / 15.0f };
	double len = sqrt (lx*lx + ly*ly);
	int i;

	glBegin (GL_TRIANGLE_FAN);
	if (len > 0) glColor3f (c[0]*0.75f, c[1]*0.75f, c[2]*0.75f);
	else glColor3f (0.5f + c[0]/2, 0.5f + c[1]/2, 0.5f + c[2]/2);
	glVertex2d (x, y);
	for (i = 0; i <= 32; i++) {
		double dx = cos (i*M_PI/16), dy = sin (i*M_PI/16);
		float l = len > 0 ? 0.6 + 0.45 * (dx*lx + dy*ly) / len : 1;
		glColor3f (c[0]*l, c[1]*l, c[2]*l);
		glVertex2d (x + r*dx, y + r*dy);
	}
	glEnd ();
}

static int nearer (const void *a, const void *b)
{
	double za = sys_at[*(const int *) a].x[2], zb = sys_at[*(const int *) b].x[2];
	return za < zb ? -1 : za > zb;
}

/* the names, where there is room left */
static void draw_names ()
{
	struct { double x, y, w; } used[MAX_BODIES];
	int n = 0, pass, i, k, side, chosen = in_space (sys.sel);

	/* the chosen one, then planets, then moons */
	for (pass = 0; pass < 3; pass++) for (i = 0; i < sys.n; i++) {
		struct Body *b = &sys.body[i];
		struct Shown *at = &sys_at[i];
		int near = i == sys.focus || b->parent == sys.focus, rgb;
		double x = 0, y, w, size;

		if (!at->shown || pass != (i == chosen ? 0 : near ? 1 : 2)) continue;
		if (pass == 2 && at->orbit < 14) continue;
		body_look (b, &rgb, &size);
		y = at->x[1] - 4; w = 5.5 * strlen (b->name);
		if (y < 14 || y > 158) continue;
		/* on its right, else on its left */
		for (side = 0; side < 2; side++) {
			x = side ? at->x[0] - size - 2 - w : at->x[0] + size + 2;
			if (x < 0 || x + w > 318) continue;
			for (k = 0; k < n; k++)
				if (x < used[k].x + used[k].w && used[k].x < x + w && fabs (y - used[k].y) < 8) break;
			if (k == n) break;
		}
		if (side == 2) continue;
		used[n].x = x; used[n].y = y; used[n++].w = w;
		text (x, y, i == chosen ? ORANGE : near ? WHITE : GREY, "%s", b->name);
	}
}

static void draw_system_picture ()
{
	int order[MAX_BODIES], n = 0, i, k, rgb, chosen = in_space (sys.sel);
	double p[3], size;

	place_bodies ();
	glMatrixMode (GL_PROJECTION);
	glPushMatrix ();
	glLoadIdentity ();
	glOrtho (0, 320, 168, 0, -1, 1);
	glClearColor (0, 0, 0.06f, 0);
	glClear (GL_COLOR_BUFFER_BIT);
	glShadeModel (GL_SMOOTH);
	glEnable (GL_BLEND);
	glBlendFunc (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glEnable (GL_LINE_SMOOTH);
	glLineWidth (MAX (1.0f, screen_h / 500.0f));

	for (i = 0; i < sys.n; i++) {
		struct Shown *at = &sys_at[i];
		const double *c;
		if (!at->shown || i == sys.focus) continue;
		order[n++] = i;
		c = sys_at[sys.body[i].parent].x;
		glBegin (GL_LINE_LOOP);
		for (k = 0; k < 180; k++) {
			orbit_point (&sys.body[i], k * M_PI/90, p);
			/* paler at the back */
			if (i == chosen) glColor4f (1.0f, 0.65f, 0.15f, 0.65f + 0.3f*p[2]);
			else glColor4f (0.35f, 0.5f, 0.8f, (sys.body[i].parent == sys.focus ? 0.55f : 0.35f) + 0.25f*p[2]);
			glVertex2d (c[0] + at->orbit*p[0], c[1] + at->orbit*p[1]);
		}
		glEnd ();
	}
	glDisable (GL_LINE_SMOOTH);
	glLineWidth (1);

	order[n++] = sys.focus;
	qsort (order, n, sizeof (order[0]), nearer);
	for (i = 0; i < n; i++) {
		struct Body *b = &sys.body[order[i]];
		double *x = sys_at[order[i]].x, lx = 0, ly = 0;
		body_look (b, &rgb, &size);
		if (order[i] == chosen) {
			glColor3f (1.0f, 0.65f, 0.15f);
			glBegin (GL_LINE_LOOP);
			for (k = 0; k < 32; k++) glVertex2d (x[0] + (size+1.5)*cos (k*M_PI/16), x[1] + (size+1.5)*sin (k*M_PI/16));
			glEnd ();
		}
		if (!b->kind) {
			/* nothing there, stars go around it */
			glColor3f (0.5f, 0.5f, 0.5f);
			glBegin (GL_LINES);
			glVertex2d (x[0]-2, x[1]); glVertex2d (x[0]+2, x[1]);
			glVertex2d (x[0], x[1]-2); glVertex2d (x[0], x[1]+2);
			glEnd ();
			continue;
		}
		if (b->kind < KIND_STAR) {
			/* the light comes from the star in the middle, or from
			 * out of the picture: then as in the real place */
			for (k = order[i]; sys.body[k].parent >= 0; k = sys.body[k].parent) {
				orbit_point (&sys.body[k], orbit_angle (&sys.body[k]), p);
				if (sys.body[sys.body[k].parent].kind >= KIND_STAR || !sys.body[sys.body[k].parent].kind) {
					lx = -p[0]; ly = -p[1];
					break;
				}
			}
		}
		draw_ball (x[0], x[1], size, rgb, lx, ly);
	}
	glDisable (GL_BLEND);
	glPopMatrix ();
	glMatrixMode (GL_MODELVIEW);
	draw_names ();
}

/* the calendar of the game: a leap year every four */
static void draw_date ()
{
	static const char *const months = "JanFebMarAprMayJunJulAugSepOctNovDec";
	static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	int d = sys.time >> 32, y = d / 1461 * 4, m, len;

	for (d %= 1461; d >= (len = y % 4 ? 365 : 366); d -= len) y++;
	for (m = 0; d >= (len = days[m] + (m == 1 && y % 4 == 0)); m++) d -= len;
	text (250, 3, sys.running ? CYAN : GREY, "%d %.3s %d", d+1, months + 3*m, y);
	if (sys.running) text (250, 12, GREY, "%d days/s", sys_speeds[sys.speed]);
}

static void draw_orbit_facts (const struct Body *b)
{
	char far[40], time[40];

	if (b->kind == KIND_STARPORT) {
		if (b->parent >= 0) text (4, 189, GREY, "On %s", sys.body[b->parent].name);
		return;
	}
	if (b->parent < 0 || b->radius <= 0) return;
	if (b->radius > AU/20) snprintf (far, sizeof (far), "%.2f AU", b->radius / AU);
	else snprintf (far, sizeof (far), "%.0f km", b->radius / 1e6);
	if (b->period > 2 * 365.25 * 86400) snprintf (time, sizeof (time), "%.1f years", b->period / (365.25 * 86400));
	else if (b->period > 2 * 86400) snprintf (time, sizeof (time), "%.1f days", b->period / 86400);
	else snprintf (time, sizeof (time), "%.1f hours", b->period / 3600);
	text (4, 189, GREY, "%s from %s, orbit in %s", far, sys.body[b->parent].name, time);
}

static void draw_system ()
{
	int i;

	if (sys.sel < sys.top) sys.top = sys.sel;
	if (sys.sel >= sys.top + SYS_LINES) sys.top = sys.sel - SYS_LINES + 1;

	begin_frame ();
	begin_text ();
	if (use_renderer == R_OLD) memset (LOGSCREEN2, 255, 320*200);
	if (help) draw_help (system_help);
	else if (!sys.list) {
		draw_system_picture ();
		draw_date ();
	} else for (i = sys.top; i < sys.n && i < sys.top + SYS_LINES; i++) {
		struct Body *b = &sys.body[i];
		int y = 16 + 10*(i - sys.top);
		text (4 + 8*b->depth, y, i == sys.sel ? ORANGE : WHITE, "%s", b->name);
		text (130, y, i == sys.sel ? ORANGE : GREY, "%s", kind_name (b->kind));
	}
	if (sys.focus && !sys.list && !help) text (4, 3, GREEN, "%s: %s", sys.name, sys.body[sys.focus].name);
	else text (4, 3, GREEN, "%s", sys.name);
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
}

static void choose_body (int px, int py)
{
	double best = 64.0;
	int i;
	for (i = 0; i < sys.n; i++) {
		double dx = sys_at[i].x[0] - px, dy = sys_at[i].x[1] - py;
		if (!sys_at[i].shown || dx*dx + dy*dy >= best) continue;
		best = dx*dx + dy*dy;
		sys.sel = i;
	}
}

static void zoom_system (double by)
{
	sys.zoom = MAX (0.2, MIN (20000.0, sys.zoom * by));
}

/* put another body in the middle, with what goes around it */
static void focus_system (int i)
{
	if (i < 0 || widest_orbit (i) <= 0) return;
	sys.focus = i;
	sys.zoom = 1;
}

/* after choosing another: it must be somewhere around the one in the middle */
static void follow_choice ()
{
	int i, target = in_space (sys.sel);
	for (i = target; i >= 0 && i != sys.focus; i = sys.body[i].parent);
	if (i < 0) focus_system (0);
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
	case SDLK_UP: if (sys.sel) sys.sel--; follow_choice (); break;
	case SDLK_DOWN: if (sys.sel < sys.n-1) sys.sel++; follow_choice (); break;
	case SDLK_PAGEUP: sys.sel = MAX (0, sys.sel - SYS_LINES); follow_choice (); break;
	case SDLK_PAGEDOWN: sys.sel = MIN (sys.n-1, sys.sel + SYS_LINES); follow_choice (); break;
	case SDLK_RIGHT: focus_system (in_space (sys.sel)); break;
	case SDLK_LEFT:
		if (sys.body[sys.focus].parent < 0) break;
		sys.sel = sys.focus;
		focus_system (sys.body[sys.focus].parent);
		break;
	case SDLK_PLUS: case SDLK_EQUALS: case SDLK_KP_PLUS: zoom_system (1.3); break;
	case SDLK_MINUS: case SDLK_KP_MINUS: zoom_system (1/1.3); break;
	case SDLK_SPACE: sys.running = !sys.running; break;
	case SDLK_c: sys.speed = MAX (0, sys.speed - 1); break;
	case SDLK_v: sys.speed = MIN (NUM_SPEEDS - 1, sys.speed + 1); break;
	case SDLK_s: sys.real_scale = !sys.real_scale; sys.zoom = 1; break;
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
			sys.tilt = MAX (0.0f, MIN (1.5708f, sys.tilt + e->motion.yrel * 3.0f / screen_h));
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
			if (e->button.clicks == 2) open_body ();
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
		else if (view == SYSTEM_VIEW && !sys.list) zoom_system (pow (1.15, e->wheel.y));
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
		if (view == SYSTEM_VIEW && sys.running)
			sys.time += (start - last) / 1000.0 * sys_speeds[sys.speed] * 4294967296.0;
		last = start;
		draw ();
		took = SDL_GetTicks () - start;
		if (took < 20) SDL_Delay (20 - took);
	}
}
