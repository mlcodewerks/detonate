#include "core/input.h"
#include "core/backend.h"
#include "device/controllers.h"
#include <libretro.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* snprintf not available in MSVC 2010 and earlier */
#include "core/msvc_compat.h"

extern retro_environment_t environ_cb;
extern retro_input_state_t input_cb;
extern struct retro_rumble_interface rumble;
extern int pad_pak_types[4];
extern int pad_present[4];
static bool libretro_supports_bitmasks = false;

extern core_rom_header ROM_HEADER;

// Some stuff from n-rage plugin
#define RD_GETSTATUS        0x00        // get status
#define RD_READKEYS         0x01        // read button values
#define RD_READPAK          0x02        // read from controllerpack
#define RD_WRITEPAK         0x03        // write to controllerpack
#define RD_RESETCONTROLLER  0xff        // reset controller
#define RD_READEEPROM       0x04        // read eeprom
#define RD_WRITEEPROM       0x05        // write eeprom

#define PAK_IO_RUMBLE       0xC000      // the address where rumble-commands are sent to

void core_input_keys( int Control, core_buttons *Keys );

static void set_input_descriptors(void)
{

      #define independent_cbuttons_map(PAD) \
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,      "A Button" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,      "B Button" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,      "C-Right" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,      "C-Left" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,      "C-Down" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,      "C-Up" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,     "Z Trigger" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,     "R Shoulder" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "L Shoulder" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START,  "Start" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT,  "D-Pad Right" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,   "D-Pad Left" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,   "D-Pad Down" },\
      { PAD, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,     "D-Pad Up" },\
      { PAD, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,  RETRO_DEVICE_ID_ANALOG_X, "Control Stick X" },\
      { PAD, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,  RETRO_DEVICE_ID_ANALOG_Y, "Control Stick Y" },\

      static struct retro_input_descriptor desc[] = {
#ifndef N64EMU_USF
         { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "GameShark button" },
#endif
         independent_cbuttons_map(0)
         independent_cbuttons_map(1)
         independent_cbuttons_map(2)
         independent_cbuttons_map(3)
         0
      };
      environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (struct retro_input_descriptor*)desc);
}

static const char *const console_labels[] = {
    "A Button", "B Button", "L Shoulder", "Start", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right",
    "C-Down", "C-Up", "C-Left", "C-Right", "Z Trigger", "R Shoulder"
};

static const char *const arcade_labels[16] = {
    "Button 1", "Button 2", "Insert Coin", "Start", "Up", "Down", "Left", "Right",
    [RETRO_DEVICE_ID_JOYPAD_R] = "Button 4", [RETRO_DEVICE_ID_JOYPAD_R2] = "Button 3"
};

/* The mahjong panel uses the first two frontend ports as one large keypad. */
static const char *const mahjong_labels[2][16] = {
    {"Mahjong A", "Mahjong B", "Insert Coin", "Start", "Mahjong C", "Mahjong D", "Mahjong E", "Mahjong F",
     "Mahjong G", "Mahjong H", "Mahjong I", "Mahjong J", "Mahjong K", "Mahjong L"},
    {"Mahjong M", "Mahjong N", NULL, NULL, "Kan", "Pon", "Chi", "Reach", "Ron"}
};

const char *core_input_button_label(enum aleck64_game arcade, unsigned port, unsigned id)
{
    if (id >= 16 || port >= 4) return NULL;
    if (arcade == ALECK64_NONE)
        return id < sizeof(console_labels) / sizeof(console_labels[0]) ? console_labels[id] :
            port == 0 && id == RETRO_DEVICE_ID_JOYPAD_L3 ? "GameShark button" : NULL;
    if (port >= 2) return NULL;
    if (port == 0 && id == RETRO_DEVICE_ID_JOYPAD_L3) return "Service";
    if (port == 0 && id == RETRO_DEVICE_ID_JOYPAD_R3) return "Test";
    if (aleck64_uses_mahjong(arcade)) return mahjong_labels[port][id];
    return arcade_labels[id];
}

void core_input_describe(enum aleck64_game arcade)
{
    if (arcade == ALECK64_NONE) {
        set_input_descriptors();
        return;
    }
    static struct retro_input_descriptor desc[2 * 18 + 1];
    unsigned count = 0;
    for (unsigned port = 0; port < 2; ++port) {
        for (unsigned id = 0; id < 16; ++id) {
            const char *label = core_input_button_label(arcade, port, id);
            if (label) desc[count++] = (struct retro_input_descriptor){ port, RETRO_DEVICE_JOYPAD, 0, id, label };
        }
        if (arcade == ALECK64_ELEVEN_BEAT) {
            desc[count++] = (struct retro_input_descriptor){ port, RETRO_DEVICE_ANALOG, 0, 0, "Stick X" };
            desc[count++] = (struct retro_input_descriptor){ port, RETRO_DEVICE_ANALOG, 0, 1, "Stick Y" };
        }
    }
    desc[count] = (struct retro_input_descriptor){0};
    environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, desc);
}

/* Controller protocol and libretro input translation. */

void core_input_rumble(unsigned port, uint16_t strength)
{
    if (port >= 4 || !rumble.set_rumble_state || (strength && !Controls[port].Present))
        return;

    rumble.set_rumble_state(port, RETRO_RUMBLE_WEAK, strength);
    rumble.set_rumble_state(port, RETRO_RUMBLE_STRONG, strength);
}

static unsigned char DataCRC( unsigned char *Data, int iLenght )
{
    unsigned char Remainder = Data[0];

    int iByte = 1;
    unsigned char bBit = 0;

    while( iByte <= iLenght )
    {
        int HighBit = ((Remainder & 0x80) != 0);
        Remainder = Remainder << 1;

        Remainder += ( iByte < iLenght && Data[iByte] & (0x80 >> bBit )) ? 1 : 0;

        Remainder ^= (HighBit) ? 0x85 : 0;

        bBit++;
        iByte += bBit/8;
        bBit %= 8;
    }

    return Remainder;
}

void core_input_command(int Control, unsigned char *Command)
{
    if ((unsigned)Control >= 4)
        return;

    unsigned char *Data = &Command[5];
    switch (Command[2])
    {
        case RD_GETSTATUS:
            break;
        case RD_READKEYS:
            break;
        case RD_READPAK:
            if (Controls[Control].accessory == ACCESSORY_RAW)
            {
                unsigned int dwAddress = (Command[3] << 8) + (Command[4] & 0xE0);

                if(( dwAddress >= 0x8000 ) && ( dwAddress < 0x9000 ) )
                    memset( Data, 0x80, 32 );
                else
                    memset( Data, 0x00, 32 );

                Data[32] = DataCRC( Data, 32 );
            }
            break;
        case RD_WRITEPAK:
            if (Controls[Control].accessory == ACCESSORY_RAW)
            {
                unsigned int dwAddress = (Command[3] << 8) + (Command[4] & 0xE0);
                Data[32] = DataCRC( Data, 32 );

                if (dwAddress == PAK_IO_RUMBLE)
                    core_input_rumble(Control, *Data ? UINT16_MAX : 0);
            }

            break;
        case RD_RESETCONTROLLER:
            break;
        case RD_READEEPROM:
            break;
        case RD_WRITEEPROM:
            break;
        }
}

/* Control-stick mapping adapted from kev4cards' ares algorithm.
 * https://github.com/ares-emulator/ares/blob/master/ares/n64/controller/gamepad/gamepad.cpp
 *
 * Copyright (c) 2004-2025 ares team, Near et al
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
static double stick_axis_response(int16_t input, double saturation, double deadzone)
{
   double position = (double)input * saturation / 32767.0;
   double magnitude = fabs(position);
   if (magnitude <= deadzone)
      return 0.0;
   return copysign((magnitude - deadzone) * saturation / (saturation - deadzone), position);
}

static void translate_analog_axes(int Control, core_buttons* Keys)
{
   const double cardinal = 85.0;
   const double diagonal = 69.0;
   const double deadzone = 7.0;
   const double sum = deadzone + diagonal;
   const double saturation = (sum + sqrt(sum * sum - 2.0 * sqrt(2.0) * diagonal * deadzone)) / sqrt(2.0);
   int16_t raw_x = input_cb(Control, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
   int16_t raw_y = input_cb(Control, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
   double x = stick_axis_response(raw_x, saturation, deadzone);
   double y = stick_axis_response(raw_y, saturation, deadzone);
   double length = hypot(x, y);

   /* Restrict square stick reports to the same radius as circular sticks. */
   if (length > saturation)
   {
      x *= saturation / length;
      y *= saturation / length;
   }

   /* The two sloping edges in each quadrant join (85,0), (69,69), (0,85).
    * Scaling by their half-plane limits is equivalent to ares' ray/gate
    * intersection, without division by an axis close to zero. */
   {
      double gate_slope = (cardinal - diagonal) / diagonal;
      double edge = fmax(fabs(x) + gate_slope * fabs(y), fabs(y) + gate_slope * fabs(x));
      if (edge > cardinal)
      {
         x *= cardinal / edge;
         y *= cardinal / edge;
      }
   }

   /* Match ares' truncation, correcting floating-point boundary noise. */
   Keys->X_AXIS = (int)copysign(fabs(x) + 1e-9, x);
   Keys->Y_AXIS = (int)copysign(fabs(y) + 1e-9, -y);
}

static uint16_t joypad_mask(unsigned port)
{
    if (!input_cb) return 0;
    if (libretro_supports_bitmasks)
        return (uint16_t)input_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK);
    uint16_t mask = 0;
    for (unsigned id = 0; id <= RETRO_DEVICE_ID_JOYPAD_R3; ++id)
        if (input_cb(port, RETRO_DEVICE_JOYPAD, 0, id)) mask |= 1u << id;
    return mask;
}

void core_input_poll_aleck64(struct aleck64 *board)
{
    const uint16_t p1 = Controls[0].Present ? joypad_mask(0) : 0;
    const uint16_t p2 = Controls[1].Present ? joypad_mask(1) : 0;
    const uint16_t pads[] = { p1, p2 };
    const unsigned buttons[] = { RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_DOWN,
        RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_B,
        RETRO_DEVICE_ID_JOYPAD_Y, RETRO_DEVICE_ID_JOYPAD_R2, RETRO_DEVICE_ID_JOYPAD_R };
    for (unsigned port = 0; port < 2; ++port) {
        board->directions_buttons[port] = 0;
        for (unsigned bit = 0; bit < sizeof(buttons) / sizeof(buttons[0]); ++bit)
            board->directions_buttons[port] |= ((pads[port] >> buttons[bit]) & 1u) << bit;
    }
    board->cabinet = ((p1 >> RETRO_DEVICE_ID_JOYPAD_START) & 1u) |
        (((p2 >> RETRO_DEVICE_ID_JOYPAD_START) & 1u) << 1) |
        (((p1 >> RETRO_DEVICE_ID_JOYPAD_SELECT) & 1u) << 2) |
        (((p2 >> RETRO_DEVICE_ID_JOYPAD_SELECT) & 1u) << 3) |
        (((p1 >> RETRO_DEVICE_ID_JOYPAD_L3) & 1u) << 4) |
        (((p1 >> RETRO_DEVICE_ID_JOYPAD_R3) & 1u) << 5);

    if (!aleck64_uses_mahjong(board->game)) return;
    /* Positive column bits. -1 identifies a disconnected matrix input. */
    static const int keys[4][6] = {
        { -1, 1, 7, 11, 17, 23 }, /* B, F, J, N, Reach */
        {  3, 0, 6, 10, 16, 20 }, /* Start, A, E, I, M, Kan */
        { -1, 4, 8, 12, 22, 24 }, /* C, G, K, Chi, Ron */
        { -1, 5, 9, 13, 21, -1 }, /* D, H, L, Pon */
    };
    static const enum retro_key keyboard[4][6] = {
        { RETROK_UNKNOWN, RETROK_b, RETROK_f, RETROK_j, RETROK_n, RETROK_LSHIFT },
        { RETROK_1, RETROK_a, RETROK_e, RETROK_i, RETROK_m, RETROK_LCTRL },
        { RETROK_UNKNOWN, RETROK_c, RETROK_g, RETROK_k, RETROK_SPACE, RETROK_z },
        { RETROK_UNKNOWN, RETROK_d, RETROK_h, RETROK_l, RETROK_LALT, RETROK_UNKNOWN },
    };
    const uint32_t keypad = p1 | ((uint32_t)p2 << 16);
    for (unsigned row = 0; row < 4; ++row) {
        board->mahjong_rows[row] = 0;
        for (unsigned column = 0; column < 6; ++column) {
            const int key = keys[row][column];
            if (key >= 0 && ((keypad & (UINT32_C(1) << key)) ||
                (input_cb && input_cb(0, RETRO_DEVICE_KEYBOARD, 0, keyboard[row][column]))))
                board->mahjong_rows[row] |= 1u << column;
        }
    }
}

void core_input_keys( int Control, core_buttons *Keys )
{
   uint16_t ret = joypad_mask(Control);
   Keys->Value = 0;

   Keys->R_DPAD       = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_RIGHT)));
   Keys->L_DPAD       = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_LEFT)));
   Keys->D_DPAD       = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_DOWN)));
   Keys->U_DPAD       = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_UP)));
   Keys->START_BUTTON = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_START)));
   Keys->Z_TRIG       = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_L2)));

      Keys->A_BUTTON  = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_B)));
      Keys->B_BUTTON  = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_Y)));
      Keys->R_CBUTTON = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_R)));
      Keys->L_CBUTTON = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_L)));
      Keys->D_CBUTTON = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_A)));
      Keys->U_CBUTTON = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_X)));
      Keys->R_TRIG    = !!((ret & (1 << RETRO_DEVICE_ID_JOYPAD_R2)));
   Keys->L_TRIG    = !!((ret & (1 <<RETRO_DEVICE_ID_JOYPAD_SELECT)));

   translate_analog_axes(Control, Keys);
}

void core_input_init(void)
{
    int i;
    libretro_supports_bitmasks = environ_cb(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, NULL);
    for( i = 0; i < 4; i++ )
    {
       Controls[i].Present = pad_present[i];
       Controls[i].RawData = 0;
       Controls[i].accessory = pad_pak_types[i] ? pad_pak_types[i] : ACCESSORY_NONE;
    }
   set_input_descriptors();
}


void core_input_read(int Control, unsigned char *Command)
{
   core_input_command(Control, Command);
}

