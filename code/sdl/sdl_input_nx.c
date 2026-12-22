/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

#ifdef USE_LOCAL_HEADERS
#	include "SDL.h"
#else
#	include <SDL.h>
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <switch.h>

#include "../client/client.h"
#include "../sys/sys_local.h"

static cvar_t *in_keyboardDebug     = NULL;
static char keyboardShiftMap[K_LAST_KEY];

static SDL_GameController *gamepad = NULL;
static SDL_Joystick *stick = NULL;

static qboolean mouseAvailable = qfalse;
static qboolean mouseActive = qfalse;

static cvar_t *in_mouse             = NULL;
static cvar_t *in_nograb;

static cvar_t *in_gyromouse          = NULL;
static cvar_t *in_gyromouse_pitch    = NULL; // Negative values invert
static cvar_t *in_gyromouse_yaw      = NULL; // Negative values invert
static cvar_t *in_gyromouse_pitch_ui = NULL; // Negative values invert (in-menu)
static cvar_t *in_gyromouse_yaw_ui   = NULL; // Negative values invert (in-menu)
static cvar_t *in_gyromouse_yaw_axis     = NULL; // 0 = .y is yaw, 1 = .z is yaw, 2 = around gravity (any hold)
static cvar_t *in_gyromouse_debug    = NULL;
static HidSixAxisSensorHandle sixAxisSensorHandles[4];
static PadState gyroPad;

#define GYRO_SAMPLES        16
#define GYRO_REFERENCE_FPS  60.0f

extern float cl_gyroX, cl_gyroY;

static cvar_t *in_gyromouse_deadzone = NULL; // resting drift to ignore, in turns per second
static u64 gyroLastSample = 0;
static qboolean gyroHaveLast = qfalse;
static float gyroUp[3];          // which way is up in the sensor's own axes
static qboolean gyroHaveUp = qfalse;
static int gyroHandle = -1;
static float gyroUiX = 0.0f, gyroUiY = 0.0f;

// true while keyboard/mouse was the last input used; read by the aim assist
qboolean in_kbmActive = qfalse;

static cvar_t *in_joystick          = NULL;
static cvar_t *in_joystickThreshold = NULL;
static cvar_t *in_joystickNo        = NULL;
static cvar_t *in_joystickUseAnalog = NULL;
static cvar_t *in_joystickSnap      = NULL;
static cvar_t *in_rumble            = NULL;

static HidVibrationDeviceHandle rumbleHandles[2];
static int rumbleCount = 0;
static u32 rumbleStyle = 0xFFFFFFFF;
static qboolean rumbleActive = qfalse;
static int rumbleStopTime = 0;
static float rumbleLow = 0.0f;
static float rumbleHigh = 0.0f;
static u32 rumbleRc = 0;
static void IN_RumbleFrame( void );

// SL/SR aren't exposed by the SDL gamepad layer, so read them from libnx directly
static PadState sidePad;
static const struct { u64 mask; int key; } sideButtons[] = {
	{ HidNpadButton_LeftSL,  K_AUX1 + 12 },
	{ HidNpadButton_LeftSR,  K_AUX1 + 13 },
	{ HidNpadButton_RightSL, K_AUX1 + 14 },
	{ HidNpadButton_RightSR, K_AUX1 + 15 },
};

static int vidRestartTime = 0;

static int in_eventTime = 0;

static SDL_Window *SDL_window = NULL;

#define CTRL(a) ((a)-'a'+1)

static void IN_ShowOSK_f( void );

/*
===============
IN_PrintKey
===============
*/
static void IN_PrintKey( const SDL_Keysym *keysym, keyNum_t key, qboolean down )
{
	if( down )
		Com_Printf( "+ " );
	else
		Com_Printf( "  " );

	Com_Printf( "Scancode: 0x%02x(%s) Sym: 0x%02x(%s)",
			keysym->scancode, SDL_GetScancodeName( keysym->scancode ),
			keysym->sym, SDL_GetKeyName( keysym->sym ) );

	if( keysym->mod & KMOD_LSHIFT )   Com_Printf( " KMOD_LSHIFT" );
	if( keysym->mod & KMOD_RSHIFT )   Com_Printf( " KMOD_RSHIFT" );
	if( keysym->mod & KMOD_LCTRL )    Com_Printf( " KMOD_LCTRL" );
	if( keysym->mod & KMOD_RCTRL )    Com_Printf( " KMOD_RCTRL" );
	if( keysym->mod & KMOD_LALT )     Com_Printf( " KMOD_LALT" );
	if( keysym->mod & KMOD_RALT )     Com_Printf( " KMOD_RALT" );
	if( keysym->mod & KMOD_LGUI )     Com_Printf( " KMOD_LGUI" );
	if( keysym->mod & KMOD_RGUI )     Com_Printf( " KMOD_RGUI" );
	if( keysym->mod & KMOD_NUM )      Com_Printf( " KMOD_NUM" );
	if( keysym->mod & KMOD_CAPS )     Com_Printf( " KMOD_CAPS" );
	if( keysym->mod & KMOD_MODE )     Com_Printf( " KMOD_MODE" );
	if( keysym->mod & KMOD_RESERVED ) Com_Printf( " KMOD_RESERVED" );

	Com_Printf( " Q:0x%02x(%s)\n", key, Key_KeynumToString( key ) );
}

#define MAX_CONSOLE_KEYS 16

/*
===============
IN_IsConsoleKey

TODO: If the SDL_Scancode situation improves, use it instead of
      both of these methods
===============
*/
static qboolean IN_IsConsoleKey( keyNum_t key, int character )
{
	typedef struct consoleKey_s
	{
		enum
		{
			QUAKE_KEY,
			CHARACTER
		} type;

		union
		{
			keyNum_t key;
			int character;
		} u;
	} consoleKey_t;

	static consoleKey_t consoleKeys[ MAX_CONSOLE_KEYS ];
	static int numConsoleKeys = 0;
	int i;

	// Only parse the variable when it changes
	if( cl_consoleKeys->modified )
	{
		char *text_p, *token;

		cl_consoleKeys->modified = qfalse;
		text_p = cl_consoleKeys->string;
		numConsoleKeys = 0;

		while( numConsoleKeys < MAX_CONSOLE_KEYS )
		{
			consoleKey_t *c = &consoleKeys[ numConsoleKeys ];
			int charCode = 0;

			token = COM_Parse( &text_p );
			if( !token[ 0 ] )
				break;

			charCode = Com_HexStrToInt( token );

			if( charCode > 0 )
			{
				c->type = CHARACTER;
				c->u.character = charCode;
			}
			else
			{
				c->type = QUAKE_KEY;
				c->u.key = Key_StringToKeynum( token );

				// 0 isn't a key
				if( c->u.key <= 0 )
					continue;
			}

			numConsoleKeys++;
		}
	}

	// If the character is the same as the key, prefer the character
	if( key == character )
		key = 0;

	for( i = 0; i < numConsoleKeys; i++ )
	{
		consoleKey_t *c = &consoleKeys[ i ];

		switch( c->type )
		{
			case QUAKE_KEY:
				if( key && c->u.key == key )
					return qtrue;
				break;

			case CHARACTER:
				if( c->u.character == character )
					return qtrue;
				break;
		}
	}

	return qfalse;
}

/*
===============
IN_TranslateSDLToQ3Key
===============
*/
static keyNum_t IN_TranslateSDLToQ3Key( SDL_Keysym *keysym, qboolean down )
{
	keyNum_t key = 0;

	if( keysym->scancode >= SDL_SCANCODE_1 && keysym->scancode <= SDL_SCANCODE_0 )
	{
		// Always map the number keys as such even if they actually map
		// to other characters (eg, "1" is "&" on an AZERTY keyboard).
		// This is required for SDL before 2.0.6, except on Windows
		// which already had this behavior.
		if( keysym->scancode == SDL_SCANCODE_0 )
			key = '0';
		else
			key = '1' + keysym->scancode - SDL_SCANCODE_1;
	}
	else if( keysym->sym >= SDLK_SPACE && keysym->sym < SDLK_DELETE )
	{
		// These happen to match the ASCII chars
		key = (int)keysym->sym;
	}
	else
	{
		switch( keysym->sym )
		{
			case SDLK_PAGEUP:       key = K_PGUP;          break;
			case SDLK_KP_9:         key = K_KP_PGUP;       break;
			case SDLK_PAGEDOWN:     key = K_PGDN;          break;
			case SDLK_KP_3:         key = K_KP_PGDN;       break;
			case SDLK_KP_7:         key = K_KP_HOME;       break;
			case SDLK_HOME:         key = K_HOME;          break;
			case SDLK_KP_1:         key = K_KP_END;        break;
			case SDLK_END:          key = K_END;           break;
			case SDLK_KP_4:         key = K_KP_LEFTARROW;  break;
			case SDLK_LEFT:         key = K_LEFTARROW;     break;
			case SDLK_KP_6:         key = K_KP_RIGHTARROW; break;
			case SDLK_RIGHT:        key = K_RIGHTARROW;    break;
			case SDLK_KP_2:         key = K_KP_DOWNARROW;  break;
			case SDLK_DOWN:         key = K_DOWNARROW;     break;
			case SDLK_KP_8:         key = K_KP_UPARROW;    break;
			case SDLK_UP:           key = K_UPARROW;       break;
			case SDLK_ESCAPE:       key = K_ESCAPE;        break;
			case SDLK_KP_ENTER:     key = K_KP_ENTER;      break;
			case SDLK_RETURN:       key = K_ENTER;         break;
			case SDLK_TAB:          key = K_TAB;           break;
			case SDLK_F1:           key = K_F1;            break;
			case SDLK_F2:           key = K_F2;            break;
			case SDLK_F3:           key = K_F3;            break;
			case SDLK_F4:           key = K_F4;            break;
			case SDLK_F5:           key = K_F5;            break;
			case SDLK_F6:           key = K_F6;            break;
			case SDLK_F7:           key = K_F7;            break;
			case SDLK_F8:           key = K_F8;            break;
			case SDLK_F9:           key = K_F9;            break;
			case SDLK_F10:          key = K_F10;           break;
			case SDLK_F11:          key = K_F11;           break;
			case SDLK_F12:          key = K_F12;           break;
			case SDLK_F13:          key = K_F13;           break;
			case SDLK_F14:          key = K_F14;           break;
			case SDLK_F15:          key = K_F15;           break;

			case SDLK_BACKSPACE:    key = K_BACKSPACE;     break;
			case SDLK_KP_PERIOD:    key = K_KP_DEL;        break;
			case SDLK_DELETE:       key = K_DEL;           break;
			case SDLK_PAUSE:        key = K_PAUSE;         break;

			case SDLK_LSHIFT:
			case SDLK_RSHIFT:       key = K_SHIFT;         break;

			case SDLK_LCTRL:
			case SDLK_RCTRL:        key = K_CTRL;          break;

#ifdef __APPLE__
			case SDLK_RGUI:
			case SDLK_LGUI:         key = K_COMMAND;       break;
#else
			case SDLK_RGUI:
			case SDLK_LGUI:         key = K_SUPER;         break;
#endif

			case SDLK_RALT:
			case SDLK_LALT:         key = K_ALT;           break;

			case SDLK_KP_5:         key = K_KP_5;          break;
			case SDLK_INSERT:       key = K_INS;           break;
			case SDLK_KP_0:         key = K_KP_INS;        break;
			case SDLK_KP_MULTIPLY:  key = K_KP_STAR;       break;
			case SDLK_KP_PLUS:      key = K_KP_PLUS;       break;
			case SDLK_KP_MINUS:     key = K_KP_MINUS;      break;
			case SDLK_KP_DIVIDE:    key = K_KP_SLASH;      break;

			case SDLK_MODE:         key = K_MODE;          break;
			case SDLK_HELP:         key = K_HELP;          break;
			case SDLK_PRINTSCREEN:  key = K_PRINT;         break;
			case SDLK_SYSREQ:       key = K_SYSREQ;        break;
			case SDLK_MENU:         key = K_MENU;          break;
			case SDLK_APPLICATION:	key = K_MENU;          break;
			case SDLK_POWER:        key = K_POWER;         break;
			case SDLK_UNDO:         key = K_UNDO;          break;
			case SDLK_SCROLLLOCK:   key = K_SCROLLOCK;     break;
			case SDLK_NUMLOCKCLEAR: key = K_KP_NUMLOCK;    break;
			case SDLK_CAPSLOCK:     key = K_CAPSLOCK;      break;

			default:
				if( !( keysym->sym & SDLK_SCANCODE_MASK ) && keysym->scancode <= 95 )
				{
					// Map Unicode characters to 95 world keys using the key's scan code.
					// FIXME: There aren't enough world keys to cover all the scancodes.
					// Maybe create a map of scancode to quake key at start up and on
					// key map change; allocate world key numbers as needed similar
					// to SDL 1.2.
					key = K_WORLD_0 + (int)keysym->scancode;
				}
				break;
		}
	}

	if( in_keyboardDebug->integer )
		IN_PrintKey( keysym, key, down );

	if( IN_IsConsoleKey( key, 0 ) )
	{
		// Console keys can't be bound or generate characters
		key = K_CONSOLE;
	}

	return key;
}

/*
===============
IN_GobbleMotionEvents
===============
*/
static void IN_GobbleMotionEvents( void )
{
	SDL_Event dummy[ 1 ];
	int val = 0;

	// Gobble any mouse motion events
	SDL_PumpEvents( );
	while( ( val = SDL_PeepEvents( dummy, 1, SDL_GETEVENT,
		SDL_MOUSEMOTION, SDL_MOUSEMOTION ) ) > 0 ) { }

	if ( val < 0 )
		Com_Printf( "IN_GobbleMotionEvents failed: %s\n", SDL_GetError( ) );
}

/*
===============
IN_ActivateMouse
===============
*/
static void IN_ActivateMouse( qboolean isFullscreen )
{
	if (!mouseAvailable || !SDL_WasInit( SDL_INIT_VIDEO ) )
		return;

	if( !mouseActive )
	{
		SDL_SetRelativeMouseMode( SDL_TRUE );
		SDL_SetWindowGrab( SDL_window, SDL_TRUE );

		IN_GobbleMotionEvents( );
	}

	// in_nograb makes no sense in fullscreen mode
	if( !isFullscreen )
	{
		if( in_nograb->modified || !mouseActive )
		{
			if( in_nograb->integer ) {
				SDL_SetRelativeMouseMode( SDL_FALSE );
				SDL_SetWindowGrab( SDL_window, SDL_FALSE );
			} else {
				SDL_SetRelativeMouseMode( SDL_TRUE );
				SDL_SetWindowGrab( SDL_window, SDL_TRUE );
			}

			in_nograb->modified = qfalse;
		}
	}

	mouseActive = qtrue;
}

/*
===============
IN_DeactivateMouse
===============
*/
static void IN_DeactivateMouse( qboolean isFullscreen )
{
	if( !SDL_WasInit( SDL_INIT_VIDEO ) )
		return;

	// Always show the cursor when the mouse is disabled,
	// but not when fullscreen
	if( !isFullscreen )
		SDL_ShowCursor( SDL_TRUE );

	if( !mouseAvailable )
		return;

	if( mouseActive )
	{
		IN_GobbleMotionEvents( );

		SDL_SetWindowGrab( SDL_window, SDL_FALSE );
		SDL_SetRelativeMouseMode( SDL_FALSE );

		// Don't warp the mouse unless the cursor is within the window
		if( SDL_GetWindowFlags( SDL_window ) & SDL_WINDOW_MOUSE_FOCUS )
			SDL_WarpMouseInWindow( SDL_window, cls.glconfig.vidWidth / 2, cls.glconfig.vidHeight / 2 );

		mouseActive = qfalse;
	}
}

// We translate axes movement into keypresses
static int joy_keys[16] = {
	K_LEFTARROW, K_RIGHTARROW,
	K_UPARROW, K_DOWNARROW,
	K_JOY17, K_JOY18,
	K_JOY19, K_JOY20,
	K_JOY21, K_JOY22,
	K_JOY23, K_JOY24,
	K_JOY25, K_JOY26,
	K_JOY27, K_JOY28
};

// translate hat events into keypresses
// the 4 highest buttons are used for the first hat ...
static int hat_keys[16] = {
	K_JOY29, K_JOY30,
	K_JOY31, K_JOY32,
	K_JOY25, K_JOY26,
	K_JOY27, K_JOY28,
	K_JOY21, K_JOY22,
	K_JOY23, K_JOY24,
	K_JOY17, K_JOY18,
	K_JOY19, K_JOY20
};

struct
{
	qboolean buttons[SDL_CONTROLLER_BUTTON_MAX + 1]; // +1 because old max was 16, current SDL_CONTROLLER_BUTTON_MAX is 15
	unsigned int oldaxes;
	int oldaaxes[MAX_JOYSTICK_AXIS];
	unsigned int oldhats;
} stick_state;

/*
==============
IN_InitKeyMaps
==============
*/
static void IN_InitKeys( void )
{
	// Not calling SDL_StartTextInput() here: on Switch SDL answers it by launching a
	// hidden inline swkbd applet that stays alive until SDL_Quit, next to the swkbd
	// that IN_SwitchKeyboard opens on demand. The L-button keyboard is the only one used.
	int i;
	for (i = 0; i < K_LAST_KEY; i++)
		keyboardShiftMap[i] = i;

	for (i='a' ; i<='z' ; i++)
		keyboardShiftMap[i] = i - 'a' + 'A';

	keyboardShiftMap['1'] = '!';
	keyboardShiftMap['2'] = '@';
	keyboardShiftMap['3'] = '#';
	keyboardShiftMap['4'] = '$';
	keyboardShiftMap['5'] = '%';
	keyboardShiftMap['6'] = '^';
	keyboardShiftMap['7'] = '&';
	keyboardShiftMap['8'] = '*';
	keyboardShiftMap['9'] = '(';
	keyboardShiftMap['0'] = ')';
	keyboardShiftMap['-'] = '_';
	keyboardShiftMap['='] = '+';
	keyboardShiftMap[','] = '<';
	keyboardShiftMap['.'] = '>';
	keyboardShiftMap['/'] = '?';
	keyboardShiftMap[';'] = ':';
	keyboardShiftMap['\''] = '"';
	keyboardShiftMap['['] = '{';
	keyboardShiftMap[']'] = '}';
	keyboardShiftMap['`'] = '~';
	keyboardShiftMap['\\'] = '|';
}

/*
===============
IN_InitJoystick
===============
*/
static void IN_InitJoystick( void )
{
	int i = 0;
	int total = 0;
	char buf[16384] = "";

	if (gamepad)
		SDL_GameControllerClose(gamepad);

	if (stick != NULL)
		SDL_JoystickClose(stick);

	stick = NULL;
	gamepad = NULL;
	memset(&stick_state, '\0', sizeof (stick_state));

	// SDL 2.0.4 requires SDL_INIT_JOYSTICK to be initialized separately from
	// SDL_INIT_GAMECONTROLLER for SDL_JoystickOpen() to work correctly,
	// despite https://wiki.libsdl.org/SDL_Init (retrieved 2016-08-16)
	// indicating SDL_INIT_JOYSTICK should be initialized automatically.
	if (!SDL_WasInit(SDL_INIT_JOYSTICK))
	{
		Com_DPrintf("Calling SDL_Init(SDL_INIT_JOYSTICK)...\n");
		if (SDL_Init(SDL_INIT_JOYSTICK) != 0)
		{
			Com_DPrintf("SDL_Init(SDL_INIT_JOYSTICK) failed: %s\n", SDL_GetError());
			return;
		}
		Com_DPrintf("SDL_Init(SDL_INIT_JOYSTICK) passed.\n");
	}

	if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER))
	{
		Com_DPrintf("Calling SDL_Init(SDL_INIT_GAMECONTROLLER)...\n");
		if (SDL_Init(SDL_INIT_GAMECONTROLLER) != 0)
		{
			Com_DPrintf("SDL_Init(SDL_INIT_GAMECONTROLLER) failed: %s\n", SDL_GetError());
			return;
		}
		Com_DPrintf("SDL_Init(SDL_INIT_GAMECONTROLLER) passed.\n");
	}

	total = SDL_NumJoysticks();
	Com_DPrintf("%d possible joysticks\n", total);

	// Print list and build cvar to allow ui to select joystick.
	for (i = 0; i < total; i++)
	{
		Q_strcat(buf, sizeof(buf), SDL_JoystickNameForIndex(i));
		Q_strcat(buf, sizeof(buf), "\n");
	}

	Cvar_Get( "in_availableJoysticks", buf, CVAR_ROM );

	if( !in_joystick->integer ) {
		Com_DPrintf( "Joystick is not active.\n" );
		SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
		return;
	}

	in_joystickNo = Cvar_Get( "in_joystickNo", "0", CVAR_ARCHIVE );
	if( in_joystickNo->integer < 0 || in_joystickNo->integer >= total )
		Cvar_Set( "in_joystickNo", "0" );

	in_joystickUseAnalog = Cvar_Get( "in_joystickUseAnalog", "1", CVAR_ARCHIVE );

	stick = SDL_JoystickOpen( in_joystickNo->integer );

	if (stick == NULL) {
		Com_DPrintf( "No joystick opened: %s\n", SDL_GetError() );
		return;
	}

	if (SDL_IsGameController(in_joystickNo->integer))
		gamepad = SDL_GameControllerOpen(in_joystickNo->integer);

	Com_DPrintf( "Joystick %d opened\n", in_joystickNo->integer );
	Com_DPrintf( "Name:       %s\n", SDL_JoystickNameForIndex(in_joystickNo->integer) );
	Com_DPrintf( "Axes:       %d\n", SDL_JoystickNumAxes(stick) );
	Com_DPrintf( "Hats:       %d\n", SDL_JoystickNumHats(stick) );
	Com_DPrintf( "Buttons:    %d\n", SDL_JoystickNumButtons(stick) );
	Com_DPrintf( "Balls:      %d\n", SDL_JoystickNumBalls(stick) );
	Com_DPrintf( "Use Analog: %s\n", in_joystickUseAnalog->integer ? "Yes" : "No" );
	Com_DPrintf( "Is gamepad: %s\n", gamepad ? "Yes" : "No" );

	SDL_JoystickEventState(SDL_QUERY);
	SDL_GameControllerEventState(SDL_QUERY);
}

/*
===============
IN_ShutdownJoystick
===============
*/
static void IN_ShutdownJoystick( void )
{
	if ( !SDL_WasInit( SDL_INIT_GAMECONTROLLER ) )
		return;

	if ( !SDL_WasInit( SDL_INIT_JOYSTICK ) )
		return;

	if (gamepad)
	{
		SDL_GameControllerClose(gamepad);
		gamepad = NULL;
	}

	if (stick)
	{
		SDL_JoystickClose(stick);
		stick = NULL;
	}

	SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
	SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
}


static qboolean KeyToAxisAndSign(int keynum, int *outAxis, int *outSign)
{
	char *bind;

	if (!keynum)
		return qfalse;

	bind = Key_GetBinding(keynum);

	if (!bind || *bind != '+')
		return qfalse;

	*outSign = 0;

	if (Q_stricmp(bind, "+forward") == 0)
	{
		*outAxis = j_forward_axis->integer;
		*outSign = j_forward->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+back") == 0)
	{
		*outAxis = j_forward_axis->integer;
		*outSign = j_forward->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+moveleft") == 0)
	{
		*outAxis = j_side_axis->integer;
		*outSign = j_side->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+moveright") == 0)
	{
		*outAxis = j_side_axis->integer;
		*outSign = j_side->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+lookup") == 0)
	{
		*outAxis = j_pitch_axis->integer;
		*outSign = j_pitch->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+lookdown") == 0)
	{
		*outAxis = j_pitch_axis->integer;
		*outSign = j_pitch->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+left") == 0)
	{
		*outAxis = j_yaw_axis->integer;
		*outSign = j_yaw->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+right") == 0)
	{
		*outAxis = j_yaw_axis->integer;
		*outSign = j_yaw->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+moveup") == 0)
	{
		*outAxis = j_up_axis->integer;
		*outSign = j_up->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+movedown") == 0)
	{
		*outAxis = j_up_axis->integer;
		*outSign = j_up->value > 0.0f ? -1 : 1;
	}

	return *outSign != 0;
}

static void IN_ProcessLeftStick( int rawX, int rawY, int *outX, int *outY )
{
	const float dead = Com_Clamp( 0.0f, 0.9f, in_joystickThreshold->value );
	const float snap = Com_Clamp( 0.0f, 22.5f, in_joystickSnap->value ) * ( M_PI / 180.0f );
	float v[2] = { rawX / 32767.0f, rawY / 32767.0f };
	float len = sqrtf( v[0] * v[0] + v[1] * v[1] );
	float out[2], scaled, cMaj, cMnr, phi;
	int maj, mnr;

	*outX = *outY = 0;

	if ( len <= dead )
		return;

	scaled = ( ( len > 1.0f ? 1.0f : len ) - dead ) / ( 1.0f - dead );
	v[0] /= len;
	v[1] /= len;

	maj = ( fabsf( v[0] ) >= fabsf( v[1] ) ) ? 0 : 1;
	mnr = 1 - maj;
	cMaj = fabsf( v[maj] );
	cMnr = fabsf( v[mnr] );
	phi = atan2f( cMnr, cMaj );

	if ( snap > 0.0f && phi < 2.0f * snap )
	{
		// fully snapped inside 'snap', blending back to the real angle by 2 * 'snap'
		float t = ( phi <= snap ) ? 0.0f : ( phi - snap ) / snap;
		float nMaj = 1.0f - t + t * cMaj;
		float nMnr = t * cMnr;
		float nLen = sqrtf( nMaj * nMaj + nMnr * nMnr );

		cMaj = nMaj / nLen;
		cMnr = nMnr / nLen;
	}

	out[maj] = ( v[maj] < 0.0f ? -cMaj : cMaj ) * scaled;
	out[mnr] = ( v[mnr] < 0.0f ? -cMnr : cMnr ) * scaled;

	*outX = (int)( 32767.0f * out[0] );
	*outY = (int)( 32767.0f * out[1] );
}

/*
===============
IN_RepeatWhileHeld

Sends a key (or a typed character) again while a button stays held: after
350 ms, then every 50 ms. It only starts if the press itself was seen here.
===============
*/
static void IN_RepeatWhileHeld( qboolean *armed, int *next, qboolean down, qboolean changed, int key, qboolean isChar )
{
	if ( changed ) {
		*armed = down;
		*next = Sys_Milliseconds( ) + 350;
	} else if ( *armed && down ) {
		const int now = Sys_Milliseconds( );

		if ( now >= *next ) {
			if ( isChar )
				Com_QueueEvent( in_eventTime, SE_CHAR, key, 0, 0, NULL );
			else
				Com_QueueEvent( in_eventTime, SE_KEY, key, qtrue, 0, NULL );
			*next = now + 50;
		}
	}
}

/*
===============
IN_GamepadMove
===============
*/
static void IN_GamepadMove( void )
{
	int i;
	int translatedAxes[MAX_JOYSTICK_AXIS];
	qboolean translatedAxesSet[MAX_JOYSTICK_AXIS];
	qboolean changed[SDL_CONTROLLER_BUTTON_MAX] = { qfalse };

	int leftStick[2] = { 0, 0 };
	qboolean menuActive = ( clc.state == CA_DISCONNECTED || clc.state == CA_CINEMATIC || ( Key_GetCatcher( ) & KEYCATCH_UI ) );

	SDL_GameControllerUpdate();

	// the stick scrolls the console while it is open, so it must not also walk you around
	if ( !menuActive && !( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) )
		IN_ProcessLeftStick( SDL_GameControllerGetAxis( gamepad, SDL_CONTROLLER_AXIS_LEFTX ),
							 SDL_GameControllerGetAxis( gamepad, SDL_CONTROLLER_AXIS_LEFTY ),
							 &leftStick[0], &leftStick[1] );

	// check buttons
	for (i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++)
	{
		qboolean pressed = SDL_GameControllerGetButton(gamepad, SDL_CONTROLLER_BUTTON_A + i);
		if (pressed != stick_state.buttons[i])
		{
			in_kbmActive = qfalse;
			Com_QueueEvent(in_eventTime, SE_KEY, K_PAD0_A + i, pressed, 0, NULL);
			stick_state.buttons[i] = pressed;
			changed[i] = qtrue;
		}
	}

	// must defer translated axes until all real axes are processed
	// must be done this way to prevent a later mapped axis from zeroing out a previous one
	if (in_joystickUseAnalog->integer)
	{
		for (i = 0; i < MAX_JOYSTICK_AXIS; i++)
		{
			translatedAxes[i] = 0;
			translatedAxesSet[i] = qfalse;
		}
	}

	// check axes
	for (i = 0; i < SDL_CONTROLLER_AXIS_MAX; i++)
	{
		int axis = SDL_GameControllerGetAxis(gamepad, SDL_CONTROLLER_AXIS_LEFTX + i);
		int oldAxis = stick_state.oldaaxes[i];

		if ( i < 2 && !menuActive )
		{
			axis = leftStick[i];
		}
		else
		{
			// Smoothly ramp from dead zone to maximum value
			float f = ((float)abs(axis) / 32767.0f - in_joystickThreshold->value) / (1.0f - in_joystickThreshold->value);

			if (f < 0.0f)
				f = 0.0f;

			axis = (int)(32767 * ((axis < 0) ? -f : f));
		}

		if (axis != oldAxis)
		{
			const int negMap[SDL_CONTROLLER_AXIS_MAX] = { K_PAD0_LEFTSTICK_LEFT,  K_PAD0_LEFTSTICK_UP,   K_PAD0_RIGHTSTICK_LEFT,  K_PAD0_RIGHTSTICK_UP, 0, 0 };
			const int posMap[SDL_CONTROLLER_AXIS_MAX] = { K_PAD0_LEFTSTICK_RIGHT, K_PAD0_LEFTSTICK_DOWN, K_PAD0_RIGHTSTICK_RIGHT, K_PAD0_RIGHTSTICK_DOWN, K_PAD0_LEFTTRIGGER, K_PAD0_RIGHTTRIGGER };

			qboolean posAnalog = qfalse, negAnalog = qfalse;
			int negKey = negMap[i];
			int posKey = posMap[i];

			// the dead zone is already applied, so this is real stick/trigger input
			if (axis)
				in_kbmActive = qfalse;

			if (in_joystickUseAnalog->integer)
			{
				int posAxis = 0, posSign = 0, negAxis = 0, negSign = 0;

				// get axes and axes signs for keys if available
				posAnalog = KeyToAxisAndSign(posKey, &posAxis, &posSign);
				negAnalog = KeyToAxisAndSign(negKey, &negAxis, &negSign);

				// positive to negative/neutral -> keyup if axis hasn't yet been set
				if (posAnalog && !translatedAxesSet[posAxis] && oldAxis > 0 && axis <= 0)
				{
					translatedAxes[posAxis] = 0;
					translatedAxesSet[posAxis] = qtrue;
				}

				// negative to positive/neutral -> keyup if axis hasn't yet been set
				if (negAnalog && !translatedAxesSet[negAxis] && oldAxis < 0 && axis >= 0)
				{
					translatedAxes[negAxis] = 0;
					translatedAxesSet[negAxis] = qtrue;
				}

				// negative/neutral to positive -> keydown
				if (posAnalog && axis > 0)
				{
					translatedAxes[posAxis] = axis * posSign;
					translatedAxesSet[posAxis] = qtrue;
				}

				// positive/neutral to negative -> keydown
				if (negAnalog && axis < 0)
				{
					translatedAxes[negAxis] = -axis * negSign;
					translatedAxesSet[negAxis] = qtrue;
				}
			}

			// keyups first so they get overridden by keydowns later

			// positive to negative/neutral -> keyup
			if (!posAnalog && posKey && oldAxis > 0 && axis <= 0)
				Com_QueueEvent(in_eventTime, SE_KEY, posKey, qfalse, 0, NULL);

			// negative to positive/neutral -> keyup
			if (!negAnalog && negKey && oldAxis < 0 && axis >= 0)
				Com_QueueEvent(in_eventTime, SE_KEY, negKey, qfalse, 0, NULL);

			// negative/neutral to positive -> keydown
			if (!posAnalog && posKey && oldAxis <= 0 && axis > 0)
				Com_QueueEvent(in_eventTime, SE_KEY, posKey, qtrue, 0, NULL);

			// positive/neutral to negative -> keydown
			if (!negAnalog && negKey && oldAxis >= 0 && axis < 0)
				Com_QueueEvent(in_eventTime, SE_KEY, negKey, qtrue, 0, NULL);

			stick_state.oldaaxes[i] = axis;
		}
	}

	// set translated axes
	if (in_joystickUseAnalog->integer)
	{
		for (i = 0; i < MAX_JOYSTICK_AXIS; i++)
		{
			if (translatedAxesSet[i])
				Com_QueueEvent(in_eventTime, SE_JOYSTICK_AXIS, i, translatedAxes[i], 0, NULL);
		}
	}

	// HACK: in menus, also generate mouse events from some of the buttons and left analog
	//       also translate dpad presses into arrow keys because UI progs don't recognize them
	if (clc.state == CA_DISCONNECTED || clc.state == CA_CINEMATIC || ( Key_GetCatcher( ) & KEYCATCH_UI ))
	{
		int mousedx = stick_state.oldaaxes[0];
		int mousedy = stick_state.oldaaxes[1];

		if ( !( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && ( abs(mousedx) > 32 || abs(mousedy) > 32 ) )
			Com_QueueEvent( in_eventTime, SE_MOUSE, mousedx / 4096, mousedy / 4096, 0, NULL );

		// NOTE: A-B and X-Y are swapped in switch-sdl2, so keep this in mind when reading this code
		// Same as the console: A is enter (it uses whatever is highlighted), X is backspace,
		// and B goes back. (While the console is open it handles these itself.)
		if (changed[SDL_CONTROLLER_BUTTON_A])
			Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE2, stick_state.buttons[SDL_CONTROLLER_BUTTON_A], 0, NULL );
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_B])
			Com_QueueEvent( in_eventTime, SE_KEY, K_ENTER, stick_state.buttons[SDL_CONTROLLER_BUTTON_B], 0, NULL );
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_Y] && stick_state.buttons[SDL_CONTROLLER_BUTTON_Y])
			Com_QueueEvent( in_eventTime, SE_CHAR, CTRL('h'), 0, 0, NULL );

		// Y to bring up console
		if (changed[SDL_CONTROLLER_BUTTON_X])
			Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, stick_state.buttons[SDL_CONTROLLER_BUTTON_X], 0, NULL );

		// show OSK if L is pressed in a menu
		// (the console branch below handles L and R while the console is open)
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_LEFTSHOULDER] && stick_state.buttons[SDL_CONTROLLER_BUTTON_LEFTSHOULDER])
			IN_ShowOSK_f( );
		// R turns the Joy-Con pointer on or off
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_RIGHTSHOULDER] && stick_state.buttons[SDL_CONTROLLER_BUTTON_RIGHTSHOULDER])
			Cmd_ExecuteString( "togglepointer" );
		// RT is a left click
		{
			static qboolean zrDown = qfalse;
			const qboolean zr = SDL_GameControllerGetAxis( gamepad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT ) > 16384;

			if (Key_GetCatcher( ) & KEYCATCH_CONSOLE)
			{
				if (zrDown)
				{
					Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, qfalse, 0, NULL );
					zrDown = qfalse;
				}
			}
			else if (zr != zrDown)
			{
				Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, zr, 0, NULL );
				zrDown = zr;
			}
		}
		// use dpad to control menu cursor (not while the console is open)
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_DPAD_UP])
			Com_QueueEvent( in_eventTime, SE_KEY, K_UPARROW, stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_UP], 0, NULL );
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_DPAD_DOWN])
			Com_QueueEvent( in_eventTime, SE_KEY, K_DOWNARROW, stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_DOWN], 0, NULL );
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_DPAD_LEFT])
			Com_QueueEvent( in_eventTime, SE_KEY, K_LEFTARROW, stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_LEFT], 0, NULL );
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_DPAD_RIGHT])
			Com_QueueEvent( in_eventTime, SE_KEY, K_RIGHTARROW, stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_RIGHT], 0, NULL );

		// holding the d-pad or X keeps going, like in the console
		if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ))
		{
			static qboolean armed[5];
			static int next[5];

			IN_RepeatWhileHeld( &armed[0], &next[0], stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_UP], changed[SDL_CONTROLLER_BUTTON_DPAD_UP], K_UPARROW, qfalse );
			IN_RepeatWhileHeld( &armed[1], &next[1], stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_DOWN], changed[SDL_CONTROLLER_BUTTON_DPAD_DOWN], K_DOWNARROW, qfalse );
			IN_RepeatWhileHeld( &armed[2], &next[2], stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_LEFT], changed[SDL_CONTROLLER_BUTTON_DPAD_LEFT], K_LEFTARROW, qfalse );
			IN_RepeatWhileHeld( &armed[3], &next[3], stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_RIGHT], changed[SDL_CONTROLLER_BUTTON_DPAD_RIGHT], K_RIGHTARROW, qfalse );
			IN_RepeatWhileHeld( &armed[4], &next[4], stick_state.buttons[SDL_CONTROLLER_BUTTON_Y], changed[SDL_CONTROLLER_BUTTON_Y], CTRL('h'), qtrue );
		}
	}
	else
	{
		// In-game, dpad down opens the console and Y closes it
		// (while it is open, down is the next command)
		static qboolean downOpened = qfalse;

		if (changed[SDL_CONTROLLER_BUTTON_DPAD_DOWN])
		{
			if (stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_DOWN])
			{
				if (!( Key_GetCatcher( ) & KEYCATCH_CONSOLE ))
				{
					Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, qtrue, 0, NULL );
					downOpened = qtrue;
				}
			}
			else if (downOpened)
			{
				Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, qfalse, 0, NULL );
				downOpened = qfalse;
			}
		}
		if (( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) && changed[SDL_CONTROLLER_BUTTON_X])
			Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, stick_state.buttons[SDL_CONTROLLER_BUTTON_X], 0, NULL );
	}

	if (Key_GetCatcher( ) & KEYCATCH_CONSOLE)
	{
		// in console: L to show OSK, R to delete
		if (changed[SDL_CONTROLLER_BUTTON_LEFTSHOULDER] && stick_state.buttons[SDL_CONTROLLER_BUTTON_LEFTSHOULDER])
			IN_ShowOSK_f( );
		if (changed[SDL_CONTROLLER_BUTTON_RIGHTSHOULDER] && stick_state.buttons[SDL_CONTROLLER_BUTTON_RIGHTSHOULDER])
			Com_QueueEvent( in_eventTime, SE_CHAR, CTRL('h'), 0, 0, NULL );
		// A to enter
		if (changed[SDL_CONTROLLER_BUTTON_B])
			Com_QueueEvent( in_eventTime, SE_KEY, K_ENTER, stick_state.buttons[SDL_CONTROLLER_BUTTON_B], 0, NULL );
		// B to type a space (SDL's A; holding repeats)
		{
			static qboolean armedSpace = qfalse;
			static int nextSpace = 0;

			if (changed[SDL_CONTROLLER_BUTTON_A] && stick_state.buttons[SDL_CONTROLLER_BUTTON_A])
				Com_QueueEvent( in_eventTime, SE_CHAR, ' ', 0, 0, NULL );
			IN_RepeatWhileHeld( &armedSpace, &nextSpace, stick_state.buttons[SDL_CONTROLLER_BUTTON_A], changed[SDL_CONTROLLER_BUTTON_A], ' ', qtrue );
		}
		// X to backspace (SDL's Y, since X and Y are swapped in switch-sdl2)
		if (changed[SDL_CONTROLLER_BUTTON_Y] && stick_state.buttons[SDL_CONTROLLER_BUTTON_Y])
			Com_QueueEvent( in_eventTime, SE_CHAR, CTRL('h'), 0, 0, NULL );
		// holding X keeps deleting
		{
			static int nextBackspace = 0;

			if (stick_state.buttons[SDL_CONTROLLER_BUTTON_Y])
			{
				const int now = Sys_Milliseconds( );

				if (changed[SDL_CONTROLLER_BUTTON_Y])
					nextBackspace = now + 350;
				else if (now >= nextBackspace)
				{
					Com_QueueEvent( in_eventTime, SE_CHAR, CTRL('h'), 0, 0, NULL );
					nextBackspace = now + 50;
				}
			}
		}
		// dpad up/down to go through previous commands
		if (changed[SDL_CONTROLLER_BUTTON_DPAD_UP])
			Com_QueueEvent( in_eventTime, SE_KEY, K_UPARROW, stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_UP], 0, NULL );
		if (changed[SDL_CONTROLLER_BUTTON_DPAD_DOWN])
			Com_QueueEvent( in_eventTime, SE_KEY, K_DOWNARROW, stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_DOWN], 0, NULL );
		// holding up or down keeps going (only if it was pressed while the console was
		// open, so the press that opened the console does not start it)
		{
			static qboolean armedUp = qfalse, armedDown = qfalse;
			static int nextHistory = 0;

			if (changed[SDL_CONTROLLER_BUTTON_DPAD_UP])
				armedUp = stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_UP];
			if (changed[SDL_CONTROLLER_BUTTON_DPAD_DOWN])
				armedDown = stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_DOWN];

			if (armedUp != armedDown)
			{
				const int now = Sys_Milliseconds( );

				if (changed[SDL_CONTROLLER_BUTTON_DPAD_UP] || changed[SDL_CONTROLLER_BUTTON_DPAD_DOWN])
					nextHistory = now + 350;
				else if (now >= nextHistory)
				{
					Com_QueueEvent( in_eventTime, SE_KEY, armedUp ? K_UPARROW : K_DOWNARROW, qtrue, 0, NULL );
					nextHistory = now + 50;
				}
			}
		}
		// left/right to move the cursor along the line being typed (holding repeats)
		{
			static int nextRepeat = 0;
			qboolean left = stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_LEFT];
			qboolean right = stick_state.buttons[SDL_CONTROLLER_BUTTON_DPAD_RIGHT];

			if (changed[SDL_CONTROLLER_BUTTON_DPAD_LEFT])
				Com_QueueEvent( in_eventTime, SE_KEY, K_LEFTARROW, left, 0, NULL );
			if (changed[SDL_CONTROLLER_BUTTON_DPAD_RIGHT])
				Com_QueueEvent( in_eventTime, SE_KEY, K_RIGHTARROW, right, 0, NULL );

			if (left != right)
			{
				int now = Sys_Milliseconds( );

				if (changed[SDL_CONTROLLER_BUTTON_DPAD_LEFT] || changed[SDL_CONTROLLER_BUTTON_DPAD_RIGHT])
					nextRepeat = now + 350;
				else if (now >= nextRepeat)
				{
					Com_QueueEvent( in_eventTime, SE_KEY, left ? K_LEFTARROW : K_RIGHTARROW, qtrue, 0, NULL );
					nextRepeat = now + 50;
				}
			}
		}
		// ZL/ZR to scroll the console log
		{
			static qboolean zlHeld = qfalse, zrHeld = qfalse;
			qboolean zl = SDL_GameControllerGetAxis( gamepad, SDL_CONTROLLER_AXIS_TRIGGERLEFT ) > 16384;
			qboolean zr = SDL_GameControllerGetAxis( gamepad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT ) > 16384;

			if (zl != zlHeld)
				Com_QueueEvent( in_eventTime, SE_KEY, K_PGUP, zlHeld = zl, 0, NULL );
			if (zr != zrHeld)
				Com_QueueEvent( in_eventTime, SE_KEY, K_PGDN, zrHeld = zr, 0, NULL );
		}
		// left stick up/down to scroll the console log, faster the further you push
		{
			static int nextScroll = 0;
			const int sy = SDL_GameControllerGetAxis( gamepad, SDL_CONTROLLER_AXIS_LEFTY );
			const int mag = abs( sy );

			if (mag > 12000)
			{
				const int now = Sys_Milliseconds( );

				if (now >= nextScroll)
				{
					const int key = ( sy < 0 ) ? K_PGUP : K_PGDN;

					Com_QueueEvent( in_eventTime, SE_KEY, key, qtrue, 0, NULL );
					Com_QueueEvent( in_eventTime, SE_KEY, key, qfalse, 0, NULL );
					nextScroll = now + 130 - ( mag - 12000 ) * 110 / 20768;
				}
			}
			else
				nextScroll = 0;
		}
	}
}


/*
===============
IN_JoyMove
===============
*/
static void IN_JoyMove( void )
{
	unsigned int axes = 0;
	unsigned int hats = 0;
	int total = 0;
	int i = 0;

	if (gamepad)
	{
		IN_GamepadMove();
		return;
	}

	if (!stick)
		return;

	SDL_JoystickUpdate();

	// update the ball state.
	total = SDL_JoystickNumBalls(stick);
	if (total > 0)
	{
		int balldx = 0;
		int balldy = 0;
		for (i = 0; i < total; i++)
		{
			int dx = 0;
			int dy = 0;
			SDL_JoystickGetBall(stick, i, &dx, &dy);
			balldx += dx;
			balldy += dy;
		}
		if (balldx || balldy)
		{
			// !!! FIXME: is this good for stick balls, or just mice?
			// Scale like the mouse input...
			if (abs(balldx) > 1)
				balldx *= 2;
			if (abs(balldy) > 1)
				balldy *= 2;
			Com_QueueEvent( in_eventTime, SE_MOUSE, balldx, balldy, 0, NULL );
		}
	}

	// now query the stick buttons...
	total = SDL_JoystickNumButtons(stick);
	if (total > 0)
	{
		if (total > ARRAY_LEN(stick_state.buttons))
			total = ARRAY_LEN(stick_state.buttons);
		for (i = 0; i < total; i++)
		{
			qboolean pressed = (SDL_JoystickGetButton(stick, i) != 0);
			if (pressed != stick_state.buttons[i])
			{
				Com_QueueEvent( in_eventTime, SE_KEY, K_JOY1 + i, pressed, 0, NULL );
				stick_state.buttons[i] = pressed;
			}
		}
	}

	// look at the hats...
	total = SDL_JoystickNumHats(stick);
	if (total > 0)
	{
		if (total > 4) total = 4;
		for (i = 0; i < total; i++)
		{
			((Uint8 *)&hats)[i] = SDL_JoystickGetHat(stick, i);
		}
	}

	// update hat state
	if (hats != stick_state.oldhats)
	{
		for( i = 0; i < 4; i++ ) {
			if( ((Uint8 *)&hats)[i] != ((Uint8 *)&stick_state.oldhats)[i] ) {
				// release event
				switch( ((Uint8 *)&stick_state.oldhats)[i] ) {
					case SDL_HAT_UP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qfalse, 0, NULL );
						break;
					case SDL_HAT_RIGHT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qfalse, 0, NULL );
						break;
					case SDL_HAT_DOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qfalse, 0, NULL );
						break;
					case SDL_HAT_LEFT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qfalse, 0, NULL );
						break;
					case SDL_HAT_RIGHTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qfalse, 0, NULL );
						break;
					case SDL_HAT_RIGHTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qfalse, 0, NULL );
						break;
					case SDL_HAT_LEFTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qfalse, 0, NULL );
						break;
					case SDL_HAT_LEFTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qfalse, 0, NULL );
						break;
					default:
						break;
				}
				// press event
				switch( ((Uint8 *)&hats)[i] ) {
					case SDL_HAT_UP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qtrue, 0, NULL );
						break;
					case SDL_HAT_RIGHT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qtrue, 0, NULL );
						break;
					case SDL_HAT_DOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qtrue, 0, NULL );
						break;
					case SDL_HAT_LEFT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qtrue, 0, NULL );
						break;
					case SDL_HAT_RIGHTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qtrue, 0, NULL );
						break;
					case SDL_HAT_RIGHTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qtrue, 0, NULL );
						break;
					case SDL_HAT_LEFTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qtrue, 0, NULL );
						break;
					case SDL_HAT_LEFTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qtrue, 0, NULL );
						break;
					default:
						break;
				}
			}
		}
	}

	// save hat state
	stick_state.oldhats = hats;

	// finally, look at the axes...
	total = SDL_JoystickNumAxes(stick);
	if (total > 0)
	{
		if (in_joystickUseAnalog->integer)
		{
			if (total > MAX_JOYSTICK_AXIS) total = MAX_JOYSTICK_AXIS;
			for (i = 0; i < total; i++)
			{
				Sint16 axis = SDL_JoystickGetAxis(stick, i);
				float f = ( (float) abs(axis) ) / 32767.0f;
				
				if( f < in_joystickThreshold->value ) axis = 0;

				if ( axis != stick_state.oldaaxes[i] )
				{
					Com_QueueEvent( in_eventTime, SE_JOYSTICK_AXIS, i, axis, 0, NULL );
					stick_state.oldaaxes[i] = axis;
				}
			}
		}
		else
		{
			if (total > 16) total = 16;
			for (i = 0; i < total; i++)
			{
				Sint16 axis = SDL_JoystickGetAxis(stick, i);
				float f = ( (float) axis ) / 32767.0f;
				if( f < -in_joystickThreshold->value ) {
					axes |= ( 1 << ( i * 2 ) );
				} else if( f > in_joystickThreshold->value ) {
					axes |= ( 1 << ( ( i * 2 ) + 1 ) );
				}
			}
		}
	}

	/* Time to update axes state based on old vs. new. */
	if (axes != stick_state.oldaxes)
	{
		for( i = 0; i < 16; i++ ) {
			if( ( axes & ( 1 << i ) ) && !( stick_state.oldaxes & ( 1 << i ) ) ) {
				Com_QueueEvent( in_eventTime, SE_KEY, joy_keys[i], qtrue, 0, NULL );
			}

			if( !( axes & ( 1 << i ) ) && ( stick_state.oldaxes & ( 1 << i ) ) ) {
				Com_QueueEvent( in_eventTime, SE_KEY, joy_keys[i], qfalse, 0, NULL );
			}
		}
	}

	/* Save for future generations. */
	stick_state.oldaxes = axes;
}

/*
===============
Touchscreen

The menus only take relative mouse movement, so a tap is turned into a move
to the top left corner (the cursor can't go past it) followed by a move out to
where the finger is, then a left click. Taps do nothing outside the menus.
===============
*/
static cvar_t *in_touchBias = NULL;
static cvar_t *in_touchDebug = NULL;
static qboolean touchHeld = qfalse;
static int touchFireRelease = 0;	// when to let go of the fire button after a tap on the end-of-game scoreboard
static qboolean touchSkipped = qfalse;	// this touch skipped a video, so lifting it must not click
static int touchLastX = -1, touchLastY = -1;
static int touchLastActive = -10000; // when the screen was last touched, in ms

static void IN_TouchCursor( float fx, float fy, qboolean log )
{
	const float vw = (float)cls.glconfig.vidWidth;
	const float vh = (float)cls.glconfig.vidHeight;
	float cx, cy, bias = 0.0f;

	if ( vw <= 0.0f || vh <= 0.0f ) {
		if ( in_touchDebug->integer ) {
			Com_Printf( "touch: no screen size yet\n" );
		}
		return;
	}

	if ( in_touchBias->integer && vw * 480.0f > vh * 640.0f ) {
		// 4:3 menus centred on a wide screen, with the cursor allowed to
		// reach into the bars at the sides
		const float scale = vh / 480.0f;
		const float px = 0.5f * ( vw - vh * ( 640.0f / 480.0f ) );

		bias = px / scale;
		cx = ( fx * vw - px ) / scale;
	} else {
		cx = fx * 640.0f;
	}
	cy = fy * 480.0f;

	if ( log && in_touchDebug->integer ) {
		Com_Printf( "touch: screen %dx%d, cursor %d, %d (bias %d)\n", (int)vw, (int)vh, (int)( cx + 0.5f ), (int)( cy + 0.5f ), (int)bias );
	}

	// These go straight to the menu instead of through the event queue, which adds
	// up mouse events that follow each other and would cancel the move to the corner.
	CL_MouseEvent( -4096, -4096, in_eventTime );
	CL_MouseEvent( (int)floorf( cx + bias + 0.5f ), (int)floorf( cy + 0.5f ), in_eventTime );
}

// reads the touch screen straight from the console (1280x720 in handheld mode)
static void IN_PollTouch( void )
{
	HidTouchScreenState state;
	const int catcher = Key_GetCatcher( );
	const qboolean menu = ( catcher & KEYCATCH_UI ) && !( catcher & KEYCATCH_CONSOLE );

	if ( touchFireRelease && Sys_Milliseconds( ) >= touchFireRelease ) {
		touchFireRelease = 0;
		Cmd_ExecuteString( "-attack" );
	}

	memset( &state, 0, sizeof( state ) );
	if ( hidGetTouchScreenStates( &state, 1 ) == 0 ) {
		return;
	}

	if ( state.count > 0 || touchHeld ) {
		touchLastActive = Sys_Milliseconds( );
	}

	if ( state.count > 0 ) {
		const int tx = (int)state.touches[0].x;
		const int ty = (int)state.touches[0].y;

		if ( !touchHeld ) {
			// a touch skips the startup videos and demos the moment the finger lands
			if ( ( ( clc.state == CA_CINEMATIC && cl_startupVideo ) || clc.demoplaying ) && catcher == 0 ) {
				touchHeld = qtrue;
				touchSkipped = qtrue;
				Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, qtrue, 0, NULL );
				Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, qfalse, 0, NULL );
				return;
			}
			// a tap on the end-of-game scoreboard presses fire, which readies up
			if ( clc.state == CA_ACTIVE && catcher == 0 && cl.snap.valid && cl.snap.ps.pm_type == PM_INTERMISSION ) {
				touchHeld = qtrue;
				touchSkipped = qtrue;
				Cmd_ExecuteString( "+attack" );
				touchFireRelease = Sys_Milliseconds( ) + 150;
				return;
			}
			if ( !menu ) {
				return;
			}
			touchHeld = qtrue;
			touchLastX = tx;
			touchLastY = ty;
			if ( in_touchDebug->integer ) {
				Com_Printf( "touch: %d, %d\n", tx, ty );
			}
			// the finger only points; the click happens when it lifts
			IN_TouchCursor( tx / 1280.0f, ty / 720.0f, qtrue );
		} else if ( menu && abs( tx - touchLastX ) + abs( ty - touchLastY ) >= 3 ) {
			touchLastX = tx;
			touchLastY = ty;
			IN_TouchCursor( tx / 1280.0f, ty / 720.0f, qfalse );
		}
	} else if ( touchHeld ) {
		touchHeld = qfalse;
		if ( menu && !touchSkipped ) {
			Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, qtrue, 0, NULL );
			Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, qfalse, 0, NULL );
		}
		touchSkipped = qfalse;
	}
}

/*
===============
IN_ProcessEvents
===============
*/
static void IN_ProcessEvents( void )
{
	SDL_Event e;
	keyNum_t key = 0;
	static keyNum_t lastKeyDown = 0;

	if( !SDL_WasInit( SDL_INIT_VIDEO ) )
			return;

	while( SDL_PollEvent( &e ) )
	{
		switch( e.type )
		{
			case SDL_KEYDOWN:
				in_kbmActive = qtrue;
				if ( e.key.repeat && Key_GetCatcher( ) == 0 )
					break;

				if( ( key = IN_TranslateSDLToQ3Key( &e.key.keysym, qtrue ) ) ) {
					Com_QueueEvent( in_eventTime, SE_KEY, key, qtrue, 0, NULL );
					if(key >= 32 && key <= 127) {
						if(e.key.keysym.mod & KMOD_LSHIFT || e.key.keysym.mod & KMOD_RSHIFT)
							key = keyboardShiftMap[key];
						Com_QueueEvent( in_eventTime, SE_CHAR, key, 0, 0, NULL );
					}
				}

				if( key == K_BACKSPACE )
					Com_QueueEvent( in_eventTime, SE_CHAR, CTRL('h'), 0, 0, NULL );
				else if( keys[K_CTRL].down && key >= 'a' && key <= 'z' )
					Com_QueueEvent( in_eventTime, SE_CHAR, CTRL(key), 0, 0, NULL );

				lastKeyDown = key;
				break;

			case SDL_KEYUP:
				if( ( key = IN_TranslateSDLToQ3Key( &e.key.keysym, qfalse ) ) )
					Com_QueueEvent( in_eventTime, SE_KEY, key, qfalse, 0, NULL );

				lastKeyDown = 0;
				break;

			case SDL_TEXTINPUT:
				if( lastKeyDown != K_CONSOLE )
				{
					char *c = e.text.text;

					// Quick and dirty UTF-8 to UTF-32 conversion
					while( *c )
					{
						int utf32 = 0;

						if( ( *c & 0x80 ) == 0 )
							utf32 = *c++;
						else if( ( *c & 0xE0 ) == 0xC0 ) // 110x xxxx
						{
							utf32 |= ( *c++ & 0x1F ) << 6;
							utf32 |= ( *c++ & 0x3F );
						}
						else if( ( *c & 0xF0 ) == 0xE0 ) // 1110 xxxx
						{
							utf32 |= ( *c++ & 0x0F ) << 12;
							utf32 |= ( *c++ & 0x3F ) << 6;
							utf32 |= ( *c++ & 0x3F );
						}
						else if( ( *c & 0xF8 ) == 0xF0 ) // 1111 0xxx
						{
							utf32 |= ( *c++ & 0x07 ) << 18;
							utf32 |= ( *c++ & 0x3F ) << 12;
							utf32 |= ( *c++ & 0x3F ) << 6;
							utf32 |= ( *c++ & 0x3F );
						}
						else
						{
							Com_DPrintf( "Unrecognised UTF-8 lead byte: 0x%x\n", (unsigned int)*c );
							c++;
						}

						if( utf32 != 0 )
						{
							if( IN_IsConsoleKey( 0, utf32 ) )
							{
								Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, qtrue, 0, NULL );
								Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, qfalse, 0, NULL );
							}
							else if( utf32 == '\n' )
							{
								Com_QueueEvent( in_eventTime, SE_KEY, K_ENTER, qtrue, 0, NULL );
								Com_QueueEvent( in_eventTime, SE_KEY, K_ENTER, qfalse, 0, NULL );
							}
							else
							{
								Com_QueueEvent( in_eventTime, SE_CHAR, utf32, 0, 0, NULL );
							}
						}
					}
				}
				break;

			case SDL_FINGERDOWN:
			case SDL_FINGERMOTION:
			case SDL_FINGERUP:
				// touches are read in IN_PollTouch
				break;

			case SDL_MOUSEMOTION:
				// touches are handled above; SDL's mouse copies of them are dropped
				if( in_touchDebug->integer > 1 )
					Com_Printf( "mouse motion: which %u, rel %d, %d\n", (unsigned int)e.motion.which, e.motion.xrel, e.motion.yrel );
				if( e.motion.which == SDL_TOUCH_MOUSEID )
					break;
				// the console can also report touches as a mouse; ignore those
				if( Sys_Milliseconds( ) - touchLastActive < 300 )
					break;
				if( e.motion.xrel || e.motion.yrel )
					in_kbmActive = qtrue;
				if( mouseActive )
				{
					if( !e.motion.xrel && !e.motion.yrel )
						break;
					Com_QueueEvent( in_eventTime, SE_MOUSE, e.motion.xrel, e.motion.yrel, 0, NULL );
				}
				break;

			case SDL_MOUSEBUTTONDOWN:
			case SDL_MOUSEBUTTONUP:
				{
					int b;
					if( in_touchDebug->integer > 1 )
						Com_Printf( "mouse button: which %u, button %d\n", (unsigned int)e.button.which, (int)e.button.button );
					if( e.button.which == SDL_TOUCH_MOUSEID || Sys_Milliseconds( ) - touchLastActive < 300 )
						break;
					in_kbmActive = qtrue;
					switch( e.button.button )
					{
						case SDL_BUTTON_LEFT:   b = K_MOUSE1;     break;
						case SDL_BUTTON_MIDDLE: b = K_MOUSE3;     break;
						case SDL_BUTTON_RIGHT:  b = K_MOUSE2;     break;
						case SDL_BUTTON_X1:     b = K_MOUSE4;     break;
						case SDL_BUTTON_X2:     b = K_MOUSE5;     break;
						default:                b = K_AUX1 + ( e.button.button - SDL_BUTTON_X2 + 1 ) % 16; break;
					}
					Com_QueueEvent( in_eventTime, SE_KEY, b,
						( e.type == SDL_MOUSEBUTTONDOWN ? qtrue : qfalse ), 0, NULL );
				}
				break;

			case SDL_MOUSEWHEEL:
				if( e.wheel.which != SDL_TOUCH_MOUSEID )
					in_kbmActive = qtrue;
				if( e.wheel.y > 0 )
				{
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELUP, qtrue, 0, NULL );
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELUP, qfalse, 0, NULL );
				}
				else if( e.wheel.y < 0 )
				{
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELDOWN, qtrue, 0, NULL );
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELDOWN, qfalse, 0, NULL );
				}
				break;

			case SDL_CONTROLLERDEVICEADDED:
			case SDL_CONTROLLERDEVICEREMOVED:
				if (in_joystick->integer)
					IN_InitJoystick();
				break;

			case SDL_QUIT:
				Cbuf_ExecuteText(EXEC_NOW, "quit Closed window\n");
				break;

			case SDL_WINDOWEVENT:
				switch( e.window.event )
				{
					case SDL_WINDOWEVENT_RESIZED:
						{
							int width, height;

							width = e.window.data1;
							height = e.window.data2;

							// ignore this event on fullscreen
							if( cls.glconfig.isFullscreen )
							{
								break;
							}

							// check if size actually changed
							if( cls.glconfig.vidWidth == width && cls.glconfig.vidHeight == height )
							{
								break;
							}

							Cvar_SetValue( "r_customwidth", width );
							Cvar_SetValue( "r_customheight", height );
							Cvar_Set( "r_mode", "-1" );

							// Wait until user stops dragging for 1 second, so
							// we aren't constantly recreating the GL context while
							// he tries to drag...
							vidRestartTime = Sys_Milliseconds( ) + 1000;
						}
						break;

					case SDL_WINDOWEVENT_MINIMIZED:    Cvar_SetValue( "com_minimized", 1 ); break;
					case SDL_WINDOWEVENT_RESTORED:
					case SDL_WINDOWEVENT_MAXIMIZED:    Cvar_SetValue( "com_minimized", 0 ); break;
					case SDL_WINDOWEVENT_FOCUS_LOST:   Cvar_SetValue( "com_unfocused", 1 ); break;
					case SDL_WINDOWEVENT_FOCUS_GAINED: Cvar_SetValue( "com_unfocused", 0 ); break;
				}
				break;

			default:
				break;
		}
	}
}

/*
===============
IN_InitGyro
===============
*/
void IN_InitGyro( void )
{
  padInitializeDefault(&gyroPad);
  hidGetSixAxisSensorHandles(&sixAxisSensorHandles[0], 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual);
  hidGetSixAxisSensorHandles(&sixAxisSensorHandles[2], 1, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey);
  hidGetSixAxisSensorHandles(&sixAxisSensorHandles[3], 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld);
  hidStartSixAxisSensor(sixAxisSensorHandles[0]);
  hidStartSixAxisSensor(sixAxisSensorHandles[1]);
  hidStartSixAxisSensor(sixAxisSensorHandles[2]);
  hidStartSixAxisSensor(sixAxisSensorHandles[3]);
}


/*
===============
IN_ProcessGyro
===============
*/
void IN_ProcessGyro( void )
{
  HidSixAxisSensorState states[GYRO_SAMPLES];
  const HidSixAxisSensorState *latest = NULL;
  double yawAngle = 0.0, pitchAngle = 0.0, elapsed = 0.0;
  float yawCounts, pitchCounts;
  qboolean menu;
  u32 style;
  int handle = -1;
  size_t count, i;
  u64 newest = 0;

  if( !in_gyromouse->integer ) {
    gyroHaveLast = qfalse;
    return;
  }

  padUpdate(&gyroPad);
  style = padGetStyleSet(&gyroPad);

  if ( style & HidNpadStyleTag_NpadHandheld )
    handle = 3;
  else if ( style & HidNpadStyleTag_NpadFullKey )
    handle = 2;
  else if ( style & HidNpadStyleTag_NpadJoyDual ) {
    // prefer the right Joy-Con, fall back to the left one
    handle = ( padGetAttributes(&gyroPad) & HidNpadAttribute_IsRightConnected ) ? 1 : 0;
  }

  if ( handle < 0 ) {
    gyroHaveLast = qfalse;
    return;
  }

  count = hidGetSixAxisSensorStates(sixAxisSensorHandles[handle], states, GYRO_SAMPLES);
  if ( count == 0 )
    return;

  for ( i = 0; i < count; i++ ) {
    if ( states[i].sampling_number >= newest ) {
      newest = states[i].sampling_number;
      latest = &states[i];
    }
  }

  // first reading, or a different controller or sensor: start from now
  // instead of replaying whatever the sensor had buffered
  if ( !gyroHaveLast || handle != gyroHandle || newest < gyroLastSample ) {
    gyroHaveLast = qtrue;
    gyroHaveUp = qfalse;
    gyroHandle = handle;
    gyroLastSample = newest;
    return;
  }

  if ( in_gyromouse_debug->integer && latest ) {
    Com_Printf("Gyroscope:        x=% .4f, y=% .4f, z=% .4f\n", latest->angular_velocity.x, latest->angular_velocity.y, latest->angular_velocity.z);
  }

  // add up every sample since the last frame, weighted by how long each lasted,
  // instead of using only the newest one
  for ( i = 0; i < count; i++ ) {
    const HidSixAxisSensorState *st = &states[i];
    double dt;

    if ( st->sampling_number <= gyroLastSample )
      continue;

    dt = (double)st->delta_time * 1e-9;
    if ( dt <= 0.0 || dt > 0.05 )
      dt = 0.005;

    float yawRate;

    // keep track of which way is up: held still the accelerometer reads
    // straight up, while the controller is being swung it is unreliable, so
    // the last good direction is kept
    {
      const float ax = st->acceleration.x, ay = st->acceleration.y, az = st->acceleration.z;
      const float amag = sqrtf( ax * ax + ay * ay + az * az );

      if ( amag > 0.85f && amag < 1.15f ) {
        float len;

        if ( !gyroHaveUp ) {
          gyroUp[0] = ax / amag;
          gyroUp[1] = ay / amag;
          gyroUp[2] = az / amag;
          gyroHaveUp = qtrue;
        } else {
          gyroUp[0] = 0.8f * gyroUp[0] + 0.2f * ax / amag;
          gyroUp[1] = 0.8f * gyroUp[1] + 0.2f * ay / amag;
          gyroUp[2] = 0.8f * gyroUp[2] + 0.2f * az / amag;
          len = sqrtf( gyroUp[0] * gyroUp[0] + gyroUp[1] * gyroUp[1] + gyroUp[2] * gyroUp[2] );
          if ( len > 0.0001f ) {
            gyroUp[0] /= len;
            gyroUp[1] /= len;
            gyroUp[2] /= len;
          }
        }
      }
    }

    // turning left and right is the spin around the way gravity points, so
    // pointing the controller left or right turns the view, but rolling it
    // like a steering wheel does not
    // (negated: the accelerometer reads the direction gravity pulls, so this would
    // otherwise turn the wrong way)
    if ( in_gyromouse_yaw_axis->integer >= 2 && gyroHaveUp )
      yawRate = -( st->angular_velocity.x * gyroUp[0] + st->angular_velocity.y * gyroUp[1] + st->angular_velocity.z * gyroUp[2] );
    else if ( in_gyromouse_yaw_axis->integer == 1 )
      yawRate = st->angular_velocity.z;
    else
      yawRate = st->angular_velocity.y;

    pitchAngle += st->angular_velocity.x * dt;
    yawAngle += yawRate * dt;
    elapsed += dt;
  }

  gyroLastSample = newest;

  if ( elapsed <= 0.0 )
    return;

  // ignore the tiny drift a resting controller reports, and fade movement in
  // above it so there is no sudden step
  {
    double dead = in_gyromouse_deadzone->value;
    double yawRate = yawAngle / elapsed;
    double pitchRate = pitchAngle / elapsed;
    double mag = sqrt( yawRate * yawRate + pitchRate * pitchRate );

    if ( dead > 0.0 ) {
      if ( mag <= dead ) {
        yawAngle = pitchAngle = 0.0;
      } else {
        double k = ( mag - dead ) / mag;
        yawAngle *= k;
        pitchAngle *= k;
      }
    }
  }

  // angle is in turns; the speed cvars are per frame at 60fps, so the feel
  // matches what it was but no longer depends on the frame rate
  menu = ( clc.state == CA_DISCONNECTED || clc.state == CA_CINEMATIC || ( Key_GetCatcher( ) & KEYCATCH_UI ) );
  if( menu ) {
    pitchCounts = (float)( pitchAngle * GYRO_REFERENCE_FPS ) * in_gyromouse_pitch_ui->value;
    yawCounts = (float)( yawAngle * GYRO_REFERENCE_FPS ) * in_gyromouse_yaw_ui->value;

    // menus only take whole mouse counts, so carry the remainder over
    gyroUiX += yawCounts;
    gyroUiY += pitchCounts;
    {
      int dx = (int)gyroUiX;
      int dy = (int)gyroUiY;

      gyroUiX -= dx;
      gyroUiY -= dy;
      if ( dx || dy )
        Com_QueueEvent( in_eventTime, SE_MOUSE, dx, dy, 0, NULL );
    }
  } else if ( clc.state == CA_ACTIVE ) {
    pitchCounts = (float)( pitchAngle * GYRO_REFERENCE_FPS ) * in_gyromouse_pitch->value;
    yawCounts = (float)( yawAngle * GYRO_REFERENCE_FPS ) * in_gyromouse_yaw->value;

    // in game it goes in as fractions of a mouse count, straight to the view
    cl_gyroX += yawCounts;
    cl_gyroY += pitchCounts;
  }
}

/*
===============
IN_ShutdownGyro
===============
*/
void IN_ShutdownGyro( void )
{
  hidStopSixAxisSensor(sixAxisSensorHandles[0]);
  hidStopSixAxisSensor(sixAxisSensorHandles[1]);
  hidStopSixAxisSensor(sixAxisSensorHandles[2]);
  hidStopSixAxisSensor(sixAxisSensorHandles[3]);
}

/*
===============
Joy-Con pointer

With both Joy-Cons detached, waving the right one around moves the menu cursor
like a Wii remote. It goes by how fast the controller is turning, so the cursor
moves while you turn it and stays put when you stop (the Joy-Con has no sensor
bar to find an absolute position from). Yaw is the turn around the way gravity
points, so it works however the Joy-Con is held; pitch is the turn around one
of the controller's own axes.
===============
*/
#define POINTER_SAMPLES 16

static cvar_t *in_pointer = NULL;          // 1 = right Joy-Con moves the menu cursor
static cvar_t *in_pointer_yaw = NULL;      // menu cursor units per full turn, negative inverts
static cvar_t *in_pointer_pitch = NULL;    // menu cursor units per full turn, negative inverts
static cvar_t *in_pointer_pitch_axis = NULL; // sensor axis that pitch turns around: 0 = x, 1 = y
static cvar_t *in_pointer_deadzone = NULL; // slowest turn that counts, in turns per second
static u64 pointerLastSample = 0;
static qboolean pointerHaveLast = qfalse;
static qboolean pointerCmdAdded = qfalse;
static float pointerUp[3] = { 0.0f, 0.0f, 1.0f };
static float pointerRemX = 0.0f, pointerRemY = 0.0f;

static void IN_TogglePointer_f( void )
{
	if ( in_pointer->integer ) {
		Cvar_Set( "in_pointer", "0" );
		Com_Printf( "joy-con pointer disabled\n" );
	} else {
		Cvar_Set( "in_pointer", "1" );
		Com_Printf( "joy-con pointer enabled\n" );
	}
}

static void IN_ProcessPointer( void )
{
	HidSixAxisSensorState states[POINTER_SAMPLES];
	const int catcher = Key_GetCatcher( );
	double yawTurns = 0.0, pitchTurns = 0.0, elapsed = 0.0;
	size_t count, i;
	u64 newest = 0;
	int dx, dy;

	if ( !in_pointer || !in_pointer->integer || !( catcher & KEYCATCH_UI ) || ( catcher & KEYCATCH_CONSOLE ) ) {
		pointerHaveLast = qfalse;
		return;
	}

	padUpdate( &gyroPad );
	if ( !( padGetStyleSet( &gyroPad ) & HidNpadStyleTag_NpadJoyDual )
		|| !( padGetAttributes( &gyroPad ) & HidNpadAttribute_IsRightConnected ) ) {
		pointerHaveLast = qfalse;
		return;
	}

	count = hidGetSixAxisSensorStates( sixAxisSensorHandles[1], states, POINTER_SAMPLES );
	if ( count == 0 ) {
		return;
	}

	for ( i = 0; i < count; i++ ) {
		if ( states[i].sampling_number > newest ) {
			newest = states[i].sampling_number;
		}
	}

	// first reading: start from now instead of replaying whatever was buffered
	if ( !pointerHaveLast || newest < pointerLastSample ) {
		pointerHaveLast = qtrue;
		pointerLastSample = newest;
		return;
	}

	for ( i = 0; i < count; i++ ) {
		const HidSixAxisSensorState *st = &states[i];
		const float ax = st->acceleration.x, ay = st->acceleration.y, az = st->acceleration.z;
		const float mag = sqrtf( ax * ax + ay * ay + az * az );
		float omega[3], up, len;
		double dt;

		if ( st->sampling_number <= pointerLastSample ) {
			continue;
		}

		dt = (double)st->delta_time * 1e-9;
		if ( dt <= 0.0 || dt > 0.05 ) {
			dt = 0.005;
		}

		// held still the accelerometer reads straight up; while it is being
		// swung the reading is unreliable, so keep the last good direction
		if ( mag > 0.85f && mag < 1.15f ) {
			pointerUp[0] = 0.8f * pointerUp[0] + 0.2f * ax / mag;
			pointerUp[1] = 0.8f * pointerUp[1] + 0.2f * ay / mag;
			pointerUp[2] = 0.8f * pointerUp[2] + 0.2f * az / mag;
			len = sqrtf( pointerUp[0] * pointerUp[0] + pointerUp[1] * pointerUp[1] + pointerUp[2] * pointerUp[2] );
			if ( len > 0.0001f ) {
				pointerUp[0] /= len;
				pointerUp[1] /= len;
				pointerUp[2] /= len;
			}
		}

		omega[0] = st->angular_velocity.x;
		omega[1] = st->angular_velocity.y;
		omega[2] = st->angular_velocity.z;

		// turning left is a turn counter-clockwise around up (negated: the
		// accelerometer reads the direction gravity pulls, so the sign is reversed)
		up = -( omega[0] * pointerUp[0] + omega[1] * pointerUp[1] + omega[2] * pointerUp[2] );
		yawTurns += up * dt;
		pitchTurns += omega[in_pointer_pitch_axis->integer ? 1 : 0] * dt;
		elapsed += dt;
	}

	pointerLastSample = newest;

	if ( elapsed <= 0.0 ) {
		return;
	}

	// ignore slow drift
	{
		const double dead = in_pointer_deadzone->value;
		const double yawRate = yawTurns / elapsed;
		const double pitchRate = pitchTurns / elapsed;
		const double mag = sqrt( yawRate * yawRate + pitchRate * pitchRate );

		if ( dead > 0.0 ) {
			if ( mag <= dead ) {
				yawTurns = pitchTurns = 0.0;
			} else {
				const double k = ( mag - dead ) / mag;

				yawTurns *= k;
				pitchTurns *= k;
			}
		}
	}

	if ( in_gyromouse_debug->integer ) {
		Com_Printf( "Pointer: up=% .2f % .2f % .2f  yaw=% .4f pitch=% .4f turns\n",
			pointerUp[0], pointerUp[1], pointerUp[2], yawTurns, pitchTurns );
	}

	// turning left or tipping the end up moves the cursor left or up
	pointerRemX -= (float)( yawTurns * in_pointer_yaw->value );
	pointerRemY -= (float)( pitchTurns * in_pointer_pitch->value );

	// the menu takes whole counts, so carry the remainder over
	dx = (int)pointerRemX;
	dy = (int)pointerRemY;
	pointerRemX -= dx;
	pointerRemY -= dy;

	if ( dx || dy ) {
		Com_QueueEvent( in_eventTime, SE_MOUSE, dx, dy, 0, NULL );
	}
}

/*
===============
IN_Frame
===============
*/
static void IN_ProcessSideButtons( void )
{
	u64 down, up;
	int i;

	padUpdate( &sidePad );
	down = padGetButtonsDown( &sidePad );
	up = padGetButtonsUp( &sidePad );

	if ( down || up )
		in_kbmActive = qfalse;

	for ( i = 0; i < ARRAY_LEN( sideButtons ); i++ )
	{
		if ( down & sideButtons[i].mask )
			Com_QueueEvent( in_eventTime, SE_KEY, sideButtons[i].key, qtrue, 0, NULL );
		if ( up & sideButtons[i].mask )
			Com_QueueEvent( in_eventTime, SE_KEY, sideButtons[i].key, qfalse, 0, NULL );
	}
}

void IN_Frame( void )
{
	qboolean loading;

	IN_JoyMove( );

	IN_ProcessSideButtons( );

	IN_PollTouch( );

	IN_RumbleFrame( );

	// If not DISCONNECTED (main menu) or ACTIVE (in game), we're loading
	loading = ( clc.state != CA_DISCONNECTED && clc.state != CA_ACTIVE );

	// update isFullscreen since it might of changed since the last vid_restart
	cls.glconfig.isFullscreen = Cvar_VariableIntegerValue( "r_fullscreen" ) != 0;

	if( !cls.glconfig.isFullscreen && ( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) )
	{
		// Console is down in windowed mode
		IN_DeactivateMouse( cls.glconfig.isFullscreen );
	}
	else if( !cls.glconfig.isFullscreen && loading )
	{
		// Loading in windowed mode
		IN_DeactivateMouse( cls.glconfig.isFullscreen );
	}
	else if( !( SDL_GetWindowFlags( SDL_window ) & SDL_WINDOW_INPUT_FOCUS ) )
	{
		// Window not got focus
		IN_DeactivateMouse( cls.glconfig.isFullscreen );
	}
	else
		IN_ActivateMouse( cls.glconfig.isFullscreen );

	IN_ProcessEvents( );

	IN_ProcessGyro( );

	IN_ProcessPointer( );

	// Set event time for next frame to earliest possible time an event could happen
	in_eventTime = Sys_Milliseconds( );

	// In case we had to delay actual restart of video system
	if( ( vidRestartTime != 0 ) && ( vidRestartTime < Sys_Milliseconds( ) ) )
	{
		vidRestartTime = 0;
		Cbuf_AddText( "vid_restart\n" );
	}
}

/*
===============
IN_RumbleSetup

Looks up the vibration devices of whatever controller is in use. Redone
whenever the controller type changes (handheld, detached Joy-Cons, Pro).
===============
*/
static void IN_RumbleSetup( void )
{
	u32 style = padGetStyleSet( &sidePad );

	if ( style == rumbleStyle ) {
		return;
	}

	rumbleStyle = style;
	rumbleCount = 0;

	hidPermitVibration( true );

	if ( style & HidNpadStyleTag_NpadHandheld ) {
		if ( R_SUCCEEDED( hidInitializeVibrationDevices( rumbleHandles, 2, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld ) ) ) {
			rumbleCount = 2;
		}
	} else if ( style & HidNpadStyleTag_NpadJoyDual ) {
		if ( R_SUCCEEDED( hidInitializeVibrationDevices( rumbleHandles, 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual ) ) ) {
			rumbleCount = 2;
		}
	} else if ( style & HidNpadStyleTag_NpadFullKey ) {
		if ( R_SUCCEEDED( hidInitializeVibrationDevices( rumbleHandles, 2, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey ) ) ) {
			rumbleCount = 2;
		}
	} else if ( style & HidNpadStyleTag_NpadJoyLeft ) {
		if ( R_SUCCEEDED( hidInitializeVibrationDevices( rumbleHandles, 1, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyLeft ) ) ) {
			rumbleCount = 1;
		}
	} else if ( style & HidNpadStyleTag_NpadJoyRight ) {
		if ( R_SUCCEEDED( hidInitializeVibrationDevices( rumbleHandles, 1, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyRight ) ) ) {
			rumbleCount = 1;
		}
	}

	Com_DPrintf( "Rumble: controller style 0x%x, %d vibration device(s)\n", style, rumbleCount );
}

/*
===============
IN_SendRumble
===============
*/
static void IN_SendRumble( float ampLow, float ampHigh )
{
	HidVibrationValue values[2];
	int i;

	for ( i = 0; i < 2; i++ ) {
		values[i].amp_low = ampLow;
		values[i].freq_low = 160.0f;
		values[i].amp_high = ampHigh;
		values[i].freq_high = 320.0f;
	}

	rumbleRc = hidSendVibrationValues( rumbleHandles, values, rumbleCount );
}

/*
===============
IN_StopRumble
===============
*/
static void IN_StopRumble( void )
{
	if ( rumbleActive && rumbleCount > 0 ) {
		IN_SendRumble( 0.0f, 0.0f );
	}
	rumbleActive = qfalse;
}

/*
===============
IN_RumblePulse

Starts a rumble that fits the amount of health just lost. Harder hits rumble
stronger and longer. in_rumble scales the strength (0 = off).
===============
*/
static void IN_RumblePulse( int damage )
{
	float strength;
	int ms;

	if ( !in_rumble || in_rumble->value <= 0.0f ) {
		return;
	}

	IN_RumbleSetup( );
	if ( rumbleCount <= 0 ) {
		return;
	}

	damage = damage < 1 ? 1 : ( damage > 100 ? 100 : damage );

	// 5 damage is a light tap, 100 or more is full strength
	strength = ( 0.15f + 0.85f * sqrtf( damage / 100.0f ) ) * Com_Clamp( 0.0f, 1.0f, in_rumble->value );
	ms = 80 + damage * 2;

	rumbleLow = strength * 0.6f;
	rumbleHigh = strength * 0.4f;
	IN_SendRumble( rumbleLow, rumbleHigh );
	rumbleActive = qtrue;
	rumbleStopTime = Sys_Milliseconds( ) + ms;
}

/*
===============
IN_DamageRumble

Called when the local player takes damage. Skipped while the keyboard or
mouse was the last input used.
===============
*/
void IN_DamageRumble( int damage )
{
	if ( in_kbmActive ) {
		return;
	}

	IN_RumblePulse( damage );
}

/*
===============
IN_RumbleFrame

Keeps a rumble going until its time is up, then ends it. The values are
sent again every frame because the controllers only buzz while they keep
being fed.
===============
*/
static void IN_RumbleFrame( void )
{
	if ( !rumbleActive ) {
		return;
	}

	if ( Sys_Milliseconds( ) - rumbleStopTime >= 0 ) {
		IN_StopRumble( );
	} else {
		IN_SendRumble( rumbleLow, rumbleHigh );
	}
}

/*
===============
IN_RumbleTest_f

rumbletest [damage]: feel what taking that much damage rumbles like.
===============
*/
static void IN_RumbleTest_f( void )
{
	int damage = Cmd_Argc( ) > 1 ? atoi( Cmd_Argv( 1 ) ) : 50;

	IN_RumbleSetup( );
	Com_Printf( "rumble: controller style 0x%x, %d vibration device(s), in_rumble %g\n",
		rumbleStyle, rumbleCount, in_rumble ? in_rumble->value : 0.0f );

	IN_RumblePulse( damage );
	Com_Printf( "rumble: last send result 0x%x\n", rumbleRc );
}

/*
===============
IN_ToggleGyro_f
===============
*/
static void IN_ToggleGyro_f( void )
{
	if ( in_gyromouse->integer ) {
		Cvar_Set( "in_gyromouse", "0" );
	} else {
		Cvar_Set( "in_gyromouse", "1" );
	}
	SCR_ShowToastState( "Gyro Aiming", in_gyromouse->integer != 0 );
}

/*
===============
IN_Init
===============
*/
void IN_Init( void *windowData )
{
	int appState;

	if( !SDL_WasInit( SDL_INIT_VIDEO ) )
	{
		Com_Error( ERR_FATAL, "IN_Init called before SDL_Init( SDL_INIT_VIDEO )" );
		return;
	}

	SDL_window = (SDL_Window *)windowData;

	Com_DPrintf( "\n------- Input Initialization -------\n" );

	if (!in_mouse) // HACK: check if this wasn't already called
	{
		Cmd_AddCommand( "showosk", IN_ShowOSK_f );
		Cmd_AddCommand( "togglegyro", IN_ToggleGyro_f );
		Cmd_AddCommand( "rumbletest", IN_RumbleTest_f );
	}

	in_keyboardDebug = Cvar_Get( "in_keyboardDebug", "0", CVAR_ARCHIVE );

	// mouse variables
	in_mouse = Cvar_Get( "in_mouse", "1", CVAR_ARCHIVE );
	in_nograb = Cvar_Get( "in_nograb", "0", CVAR_ARCHIVE );

	// 1 if the menus have bars at the sides on a wide screen, 0 if they are stretched across it
	in_touchBias = Cvar_Get( "in_touchBias", "1", CVAR_ARCHIVE );
	SDL_SetHint( "SDL_TOUCH_MOUSE_EVENTS", "0" );
	in_touchDebug = Cvar_Get( "in_touchDebug", "0", 0 );
	hidInitializeTouchScreen( );

	in_gyromouse = Cvar_Get( "in_gyromouse", "0", CVAR_ARCHIVE );
	in_gyromouse_debug = Cvar_Get( "in_gyromouse_debug", "0", CVAR_ARCHIVE );
	in_gyromouse_yaw_axis = Cvar_Get( "in_gyromouse_yaw_axis", "2", CVAR_ARCHIVE );
	in_gyromouse_pitch = Cvar_Get( "in_gyromouse_pitch", "-27.0", CVAR_ARCHIVE );
	in_gyromouse_yaw = Cvar_Get( "in_gyromouse_yaw", "-30.0", CVAR_ARCHIVE );
	in_gyromouse_pitch_ui = Cvar_Get( "in_gyromouse_pitch_ui", "0.0", CVAR_ARCHIVE );
	in_gyromouse_yaw_ui = Cvar_Get( "in_gyromouse_yaw_ui", "0.0", CVAR_ARCHIVE );
	in_gyromouse_deadzone = Cvar_Get( "in_gyromouse_deadzone", "0.005", CVAR_ARCHIVE );

	in_joystick = Cvar_Get( "in_joystick", "1", CVAR_ARCHIVE|CVAR_LATCH );
	in_joystickThreshold = Cvar_Get( "joy_threshold", "0.15", CVAR_ARCHIVE );

	in_joystickSnap = Cvar_Get( "in_joystickSnap", "15", CVAR_ARCHIVE );
	in_rumble = Cvar_Get( "in_rumble", "1", CVAR_ARCHIVE );

	mouseAvailable = ( in_mouse->value != 0 );
	IN_DeactivateMouse( Cvar_VariableIntegerValue( "r_fullscreen" ) != 0 );

	appState = SDL_GetWindowFlags( SDL_window );
	Cvar_SetValue( "com_unfocused",	!( appState & SDL_WINDOW_INPUT_FOCUS ) );
	Cvar_SetValue( "com_minimized", appState & SDL_WINDOW_MINIMIZED );

	IN_InitJoystick( );

	IN_InitGyro( );

	in_pointer = Cvar_Get( "in_pointer", "0", CVAR_ARCHIVE );
	in_pointer_yaw = Cvar_Get( "in_pointer_yaw", "10400", CVAR_ARCHIVE );
	in_pointer_pitch = Cvar_Get( "in_pointer_pitch", "10400", CVAR_ARCHIVE );
	in_pointer_pitch_axis = Cvar_Get( "in_pointer_pitch_axis", "0", CVAR_ARCHIVE );
	in_pointer_deadzone = Cvar_Get( "in_pointer_deadzone", "0.01", CVAR_ARCHIVE );
	if ( !pointerCmdAdded ) {
		Cmd_AddCommand( "togglepointer", IN_TogglePointer_f );
		pointerCmdAdded = qtrue;
	}

	padInitializeDefault( &sidePad );

	IN_InitKeys( );

	Com_DPrintf( "------------------------------------\n" );
}

/*
===============
IN_Shutdown
===============
*/
void IN_Shutdown( void )
{
	SDL_StopTextInput( );

	IN_StopRumble( );

	IN_DeactivateMouse( Cvar_VariableIntegerValue( "r_fullscreen" ) != 0 );
	mouseAvailable = qfalse;

	IN_ShutdownJoystick( );

	IN_ShutdownGyro( );

	SDL_window = NULL;
}

/*
===============
IN_Restart
===============
*/
void IN_Restart( void )
{
	IN_ShutdownJoystick( );
	IN_Init( SDL_window );
}

/*
===============
IN_SwitchKeyboard
===============
*/
void IN_SwitchKeyboard( char *out, int out_len )
{
	SwkbdConfig kbd;
	char tmp_out[out_len + 1];
	Result rc;
	tmp_out[0] = 0;

	// make sure SDL's inline keyboard applet is not running alongside this one
	if ( SDL_IsTextInputActive( ) )
		SDL_StopTextInput( );

	rc = swkbdCreate( &kbd, 0 );
	if (R_SUCCEEDED( rc )) {
		swkbdConfigMakePresetDefault( &kbd );
		swkbdConfigSetInitialText( &kbd, out );
		rc = swkbdShow( &kbd, tmp_out, out_len );
		if (R_SUCCEEDED( rc ))
			strncpy( out, tmp_out, out_len ); 
		swkbdClose( &kbd );
	}
}

/*
=============
IN_ShowOSK_f
=============
*/
static void IN_ShowOSK_f( void )
{
	static char buffer[1024];
	int len = 0;
	SDL_Event ev;
	buffer[0] = '\0';

	IN_SwitchKeyboard( buffer, sizeof( buffer )-1 );
	len = strlen( buffer );

	ev.type = SDL_TEXTINPUT;
	ev.text.type = SDL_TEXTINPUT;
	ev.text.timestamp = SDL_GetTicks();
	ev.text.windowID = 0;
	for (int i = 0; i < len; i += 31)
	{
		strncpy( ev.text.text, buffer + i, sizeof( ev.text.text )-1 );
		SDL_PeepEvents( &ev, 1, SDL_ADDEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT );
	}
}
