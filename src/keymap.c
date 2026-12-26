/*
  Hatari - main.c

  This file is distributed under the GNU Public License, version 2 or at
  your option any later version. Read the file gpl.txt for details.

  Here we process a key press and the remapping of the scancodes.
*/

#include <SDL.h>

#include "main.h"
#include "keymap.h"
#include "paths.h"
#include "input.h"
#include "joystick.h"
#include "shortcut.h"
#include "screen.h"

/*-----------------------------------------------------------------------*/
/*
  Remap table of PC keys to ST scan codes, -ve is invalid key (ie doesn't occur on ST)

  PC Keyboard:-

    Esc  F1  F2  F3  F4    F5  F6  F7  F8    F9  F10 F11 F12       Print Scroll Pause

     1   59  60  61  62    63  64  65  66    67  68  87  88                70     69


�  !   "   �   $   %   ^   &   *   (   )   _   +                                 Page
`  1   2   3   4   5   6   7   8   9   0   -   =   <-               Ins   Home    Up

41 2   3   4   5   6   7   8   9   10  11  12  13  14               82     71     73
                                                                    --     --     --
                                                       |
                                             {   }     |                         Page
Tab  Q   W   E   R   T   Y   U   I   O   P   [   ] <----            Del   End    Down

15   16  17  18  19  20  21  22  23  24  25  26  27  28             83     79     81
                                                                    --     --     --

                                           :   @   ~                       ^
Caps   A   S   D   F   G   H   J   K   L   ;   '   #                       |

58     30  31  32  33  34  35  36  37  38  39  40  43                      72
                                                                           --

^   |                               <   >   ?   ^
|   \   Z   X   C   V   B   N   M   ,   .   /   |                     <-   |   ->

42  86  44  45  46  47  48  49  50  51  52  53  54                    75   80  77
                                                                      --   --  --

Ctrl  Alt          SPACE             Alt Gr      Ctrl

 29    56            57                56         29
                                                  --

  And:-

Num
Lock   /    *    -

69     53   55   74
--     --

 7    8     9    +
Home  ^   Pg Up

71    72    73   78


4     5     6
<-          ->

75    76    77


1     2     3
End   |   Pg Dn  Enter

79    70    81    28
                  --

0     .
Ins   Del

82    83


*/

/* List of ST scan codes to NOT de-bounce when running in maximum speed */
static char DebounceExtendedKeys[] =
    {
        0x1d, /* CTRL */
        0x2a, /* Left SHIFT */
        0x01, /* ESC */
        0x38, /* ALT */
        0x36, /* Right SHIFT */
        0     /* term */
};

static SDL_Joystick *joystick;

/*-----------------------------------------------------------------------*/
/*
  Initialization / Deinitialization.
*/
void Keymap_Init(void)
{
    if (SDL_NumJoysticks())
    {
        joystick = SDL_JoystickOpen(0);
        joystick_read_config(Paths_Resource("joystick.ini"));
    }
}

void Keymap_UnInit(void)
{
    if (joystick)
        SDL_JoystickClose(joystick);
}

/*-----------------------------------------------------------------------*/
/*
  ST scan code of the letter or digit a key types, whatever the layout of the
  keyboard: 'a' is 'a' on an AZERTY one too. 0 for other keys.
*/
static char Keymap_CharacterToST(SDL_Keycode sym)
{
    static const char letters[26] = {
        /* a     b     c     d     e     f     g     h     i     j     k     l     m */
        0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        /* n     o     p     q     r     s     t     u     v     w     x     y     z */
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c};

    if (sym >= SDLK_a && sym <= SDLK_z)
        return letters[sym - SDLK_a];
    if (sym == SDLK_0)
        return 0x0b;
    if (sym >= SDLK_1 && sym <= SDLK_9)
        return 0x02 + (sym - SDLK_1);
    if (sym == SDLK_LESS)
        return 0x60;
    return 0;
}

/*-----------------------------------------------------------------------*/
/*
  ST scan code of a key from its place on the keyboard, for all others.
  (So the top row of an AZERTY keyboard, which types '&' and friends without
  shift, still gives digits.) -1 for keys the ST does not have.
*/
static char Keymap_PositionToST(SDL_Scancode scan)
{
    if (scan >= SDL_SCANCODE_1 && scan <= SDL_SCANCODE_0)
        return 0x02 + (scan - SDL_SCANCODE_1);
    if (scan >= SDL_SCANCODE_F1 && scan <= SDL_SCANCODE_F10)
        return 0x3b + (scan - SDL_SCANCODE_F1);
    /* letter keys that type something else than a letter */
    if (scan >= SDL_SCANCODE_A && scan <= SDL_SCANCODE_Z)
        return Keymap_CharacterToST(SDLK_a + (scan - SDL_SCANCODE_A));

    switch (scan)
    {
    case SDL_SCANCODE_ESCAPE:         return 0x01;
    case SDL_SCANCODE_MINUS:          return 0x0c;
    case SDL_SCANCODE_EQUALS:         return 0x0d;
    case SDL_SCANCODE_BACKSPACE:      return 0x0e;
    case SDL_SCANCODE_TAB:            return 0x0f;
    case SDL_SCANCODE_LEFTBRACKET:    return 0x1a;
    case SDL_SCANCODE_RIGHTBRACKET:   return 0x1b;
    case SDL_SCANCODE_RETURN:         return 0x1c;
    case SDL_SCANCODE_LCTRL:
    case SDL_SCANCODE_RCTRL:          return 0x1d;
    case SDL_SCANCODE_SEMICOLON:      return 0x27;
    case SDL_SCANCODE_APOSTROPHE:     return 0x28;
    case SDL_SCANCODE_GRAVE:          return 0x29;
    case SDL_SCANCODE_LSHIFT:         return 0x2a;
    case SDL_SCANCODE_BACKSLASH:
    case SDL_SCANCODE_NONUSHASH:      return 0x2b;
    case SDL_SCANCODE_COMMA:          return 0x33;
    case SDL_SCANCODE_PERIOD:         return 0x34;
    case SDL_SCANCODE_SLASH:          return 0x35;
    case SDL_SCANCODE_RSHIFT:         return 0x36;
    case SDL_SCANCODE_LALT:
    case SDL_SCANCODE_RALT:           return 0x38;
    case SDL_SCANCODE_SPACE:          return 0x39;
    case SDL_SCANCODE_CAPSLOCK:       return 0x3a;
    case SDL_SCANCODE_HOME:           return 0x47;
    case SDL_SCANCODE_UP:             return 0x48;
    case SDL_SCANCODE_KP_MINUS:       return 0x4a;
    case SDL_SCANCODE_LEFT:           return 0x4b;
    case SDL_SCANCODE_RIGHT:          return 0x4d;
    case SDL_SCANCODE_KP_PLUS:        return 0x4e;
    case SDL_SCANCODE_DOWN:           return 0x50;
    case SDL_SCANCODE_INSERT:         return 0x52;
    case SDL_SCANCODE_DELETE:         return 0x53;
    case SDL_SCANCODE_NONUSBACKSLASH: return 0x56;
    case SDL_SCANCODE_END:            return 0x60; /* "<>" on German Atari kbd */
    case SDL_SCANCODE_KP_DIVIDE:      return 0x65;
    case SDL_SCANCODE_KP_MULTIPLY:    return 0x66;
    case SDL_SCANCODE_KP_PERIOD:      return 0x71;
    case SDL_SCANCODE_KP_ENTER:       return 0x72;
    default:                          return -1;
    }
}

/*-----------------------------------------------------------------------*/
/*
  Remap a keypad key to ST scan code. We use a separate function for this
  so that we can easily toggle between number and cursor mode with the
  numlock key.
*/
static char Keymap_GetKeyPadScanCode(SDL_Keysym *pKeySym)
{
    if (SDL_GetModState() & KMOD_NUM)
    {
        switch (pKeySym->sym)
        {
        case SDLK_KP_0:
            return 0x70; /* NumPad 0 */
        case SDLK_KP_1:
            return 0x6d; /* NumPad 1 */
        case SDLK_KP_2:
            return 0x6e; /* NumPad 2 */
        case SDLK_KP_3:
            return 0x6f; /* NumPad 3 */
        case SDLK_KP_4:
            return 0x6a; /* NumPad 4 */
        case SDLK_KP_5:
            return 0x6b; /* NumPad 5 */
        case SDLK_KP_6:
            return 0x6c; /* NumPad 6 */
        case SDLK_KP_7:
            return 0x67; /* NumPad 7 */
        case SDLK_KP_8:
            return 0x68; /* NumPad 8 */
        case SDLK_KP_9:
            return 0x69; /* NumPad 9 */
        default:
            break;
        }
    }
    else
    {
        switch (pKeySym->sym)
        {
        case SDLK_KP_0:
            return 0x70; /* NumPad 0 */
        case SDLK_KP_1:
            return 0x6d; /* NumPad 1 */
        case SDLK_KP_2:
            return 0x50; /* Cursor down */
        case SDLK_KP_3:
            return 0x6f; /* NumPad 3 */
        case SDLK_KP_4:
            return 0x4b; /* Cursor left */
        case SDLK_KP_5:
            return 0x50; /* Cursor down (again?) */
        case SDLK_KP_6:
            return 0x4d; /* Cursor right */
        case SDLK_KP_7:
            return 0x52; /* Insert - good for Dungeon Master */
        case SDLK_KP_8:
            return 0x48; /* Cursor up */
        case SDLK_KP_9:
            return 0x47; /* Home - again for Dungeon Master */
        default:
            break;
        }
    }

    return -1;
}

/*-----------------------------------------------------------------------*/
/*
  Remap SDL Key to ST Scan code
*/
char Keymap_RemapKeyToSTScanCode(SDL_Keysym *pKeySym)
{
    char code;

    /* Check for keypad first so we can handle numlock */
    code = Keymap_GetKeyPadScanCode(pKeySym);
    if (code != (char)-1)
        return code;

    code = Keymap_CharacterToST(pKeySym->sym);
    if (code)
        return code;

    return Keymap_PositionToST(pKeySym->scancode);
}

/*-----------------------------------------------------------------------*/
/*
  Scan list of keys to NOT de-bounce when running in maximum speed, eg ALT,SHIFT,CTRL etc...
  Return TRUE if key requires de-bouncing
*/
BOOL Keymap_DebounceSTKey(char STScanCode)
{
    int i = 0;

    /* We should de-bounce all non extended keys, eg leave ALT,SHIFT,CTRL etc... held */
    while (DebounceExtendedKeys[i])
    {
        if (STScanCode == DebounceExtendedKeys[i])
            return (FALSE);
        i++;
    }

    /* De-bounce key */
    return (TRUE);

    /* Do not de-bounce key */
    return (FALSE);
}

/*-----------------------------------------------------------------------*/
/*
  Debounce any PC key held down if running with key repeat disabled
  This is called each ST frame, so keys get held down for one VBL which is enough for 68000 code to scan
*/
void Keymap_DebounceAllKeys(void)
{
    /* Return if we aren't in maximum speed or have not disabled key repeat */
    return;
}

/*-----------------------------------------------------------------------*/
/*
  User press key down
*/
void Keymap_KeyDown(SDL_Keysym *sdlkey)
{
    BOOL bPreviousKeyState;
    char STScanCode;
    int symkey = sdlkey->sym;
    // int scankey = sdlkey->scancode;
    int modkey = sdlkey->mod;

    /*fprintf(stderr, "keydown: sym=%i scan=%i mod=$%x\n",symkey, scankey, modkey);*/

    /* Handle special keys */
    if (symkey == SDLK_MODE || symkey == SDLK_LGUI || symkey == SDLK_NUMLOCKCLEAR)
    {
        /* Ignore modifier keys that aren't passed to the ST */
        return;
    }
    else if (symkey == SDLK_F11 || symkey == SDLK_F12)
    {
        ShortCutKey.Key = symkey;
        return;
    }

    /* Set down */
    bPreviousKeyState = input.key_states[sdlkey->scancode];
    input.key_states[sdlkey->scancode] = TRUE;

    /* If pressed short-cut key, retain keypress until safe to execute (start of VBL) */
    if ((modkey & KMOD_MODE) || (modkey & KMOD_RGUI) || (modkey & KMOD_CTRL))
    {
        ShortCutKey.Key = symkey;
        if (modkey & (KMOD_LCTRL | KMOD_RCTRL))
            ShortCutKey.bCtrlPressed = TRUE;
        if (modkey & (KMOD_LSHIFT | KMOD_RSHIFT))
            ShortCutKey.bShiftPressed = TRUE;
    }
    else
    {
        STScanCode = Keymap_RemapKeyToSTScanCode(sdlkey);
        if (STScanCode != (char)-1)
        {
            if (!bPreviousKeyState)
                Input_PressSTKey(STScanCode, TRUE);
        }
    }
}

/*-----------------------------------------------------------------------*/
/*
  User released key
*/
void Keymap_KeyUp(SDL_Keysym *sdlkey)
{
    char STScanCode;
    int symkey = sdlkey->sym;
    // int scankey = sdlkey->scancode;

    /*fprintf(stderr, "keyup: sym=%i scan=%i mod=$%x\n",symkey, scankey, modkey);*/

    /* Handle special keys */
    if (symkey == SDLK_MODE || symkey == SDLK_LGUI || symkey == SDLK_NUMLOCKCLEAR)
    {
        /* Ignore modifier keys that aren't passed to the ST */
        return;
    }
    else if (symkey == SDLK_F11 || symkey == SDLK_F12)
    {
        return;
    }

    /* Release key (only if was pressed) */
    if (input.key_states[sdlkey->scancode])
    {
        STScanCode = Keymap_RemapKeyToSTScanCode(sdlkey);
        if (STScanCode != (char)-1)
        {
            Input_PressSTKey(STScanCode, FALSE);
        }
    }

    input.key_states[sdlkey->scancode] = FALSE;
}
