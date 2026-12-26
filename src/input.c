
#include <SDL_endian.h>
#include <SDL_mouse.h>
#include <SDL_events.h>

#include "main.h"
#include "input.h"
#include "../m68000.h"
#include "shortcut.h"
#include "screen.h"

INPUT input;

void Call_GetMouseInput()
{
	short *mouse_mov, *mouse_abs;
	unsigned long params;
	int buttons, x, y;

	params = GetReg(REG_A7);
	params -= SIZE_WORD;
	/* Pointer passed to struct:
	 *   word mouse_motion_x
	 *   word mouse_motion_y
	 *   word mouse_buttons
	 */

	mouse_mov = (short *)(STRam + STMemory_ReadLong(params + SIZE_WORD));
	mouse_abs = (short *)(STRam + STMemory_ReadLong(params + SIZE_WORD + SIZE_LONG));

	/* lazy lazy lazy lazy */
	if ((abs(input.motion_x) > 100) || (abs(input.motion_y) > 100)) {
		input.motion_x = input.motion_y = 0;
	}

	mouse_mov[0] = SDL_SwapBE16(SDL_SwapBE16(mouse_mov[0]) + input.motion_x);
	mouse_mov[1] = SDL_SwapBE16(SDL_SwapBE16(mouse_mov[1]) + input.motion_y);

	/* One change of the buttons at a time, so that a click shorter than the
	 * time between two calls (20ms) is not missed, and lands where it was
	 * made even if the pointer has moved since */
	if (input.mbuf_head != input.mbuf_tail) {
		buttons = input.mousebut_buf[input.mbuf_head].buttons;
		x = input.mousebut_buf[input.mbuf_head].x;
		y = input.mousebut_buf[input.mbuf_head].y;
		input.mbuf_head++;
		input.mbuf_head %= SIZE_MOUSEBUF;
	} else {
		buttons = input.cur_mousebut_state;
		x = input.abs_x;
		y = input.abs_y;
	}
	mouse_abs[0] = SDL_SwapBE16(320 * x / screen_w);
	mouse_abs[1] = SDL_SwapBE16(200 * y / screen_h);
	mouse_mov[2] = SDL_SwapBE16(0xf8 | buttons);

	input.motion_x = input.motion_y = 0;
}

void Call_GetKeyboardEvent()
{
	if ((input.buf_head) != (input.buf_tail)) {
		SetReg(REG_D0, input.key_buf[input.buf_head++]);
		input.buf_head %= SIZE_KEYBUF;
	} else {
		SetReg(REG_D0, 0);
	}
}

/* Interrupt as required */
void Input_Update()
{
	if ((input.buf_head != input.buf_tail) ||
		(input.motion_x) ||
		(input.motion_y) ||
		(input.mbuf_head != input.mbuf_tail))
	{
		// FlagException (1);
	}
}

void Input_PressSTKey(unsigned char ScanCode, BOOL bPress)
{
	if (!bPress) {
		ScanCode |= 0x80;
	}
	input.key_buf[input.buf_tail++] = ScanCode;
	input.buf_tail %= SIZE_KEYBUF;
}

static BOOL cursor_shown = TRUE;

/* The mouse is kept in the window while the right button is held, for the
 * controls, or on demand (Ctrl-M). If on top of that the game hides the
 * pointer, it can move forever without being stopped by the edges. */
void Input_UpdateGrab()
{
	BOOL grab = (input.cur_mousebut_state & 0x1) || bGrabMouse;

	SDL_SetWindowGrab(sdl_window, grab ? SDL_TRUE : SDL_FALSE);
	SDL_SetRelativeMouseMode(grab && !cursor_shown ? SDL_TRUE : SDL_FALSE);
}

void Input_ShowCursor(BOOL show)
{
	if (show == cursor_shown) return;
	cursor_shown = show;
	SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE);
	Input_UpdateGrab();
}

static void queue_mouse_buttons()
{
	input.mousebut_buf[input.mbuf_tail].buttons = input.cur_mousebut_state;
	input.mousebut_buf[input.mbuf_tail].x = input.abs_x;
	input.mousebut_buf[input.mbuf_tail].y = input.abs_y;
	input.mbuf_tail = (input.mbuf_tail + 1) % SIZE_MOUSEBUF;
}

void Input_MousePress(int button)
{
	if (button == SDL_BUTTON_RIGHT) {
		input.cur_mousebut_state |= 0x1;
	} else if (button == SDL_BUTTON_LEFT) {
		input.cur_mousebut_state |= 0x2;
	} else {
		return;
	}
	Input_UpdateGrab();

	queue_mouse_buttons();
}

void Input_MouseRelease(int button)
{
	if (button == SDL_BUTTON_RIGHT) {
		input.cur_mousebut_state &= ~0x1;
	} else if (button == SDL_BUTTON_LEFT) {
		input.cur_mousebut_state &= ~0x2;
	} else {
		return;
	}
	queue_mouse_buttons();

	Input_UpdateGrab();
}
