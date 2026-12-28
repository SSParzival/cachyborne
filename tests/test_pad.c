// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#define _GNU_SOURCE
#include <assert.h>
#include <unistd.h>
#include <SDL3/SDL.h>
static unsigned gamepad_scan_calls;
static SDL_JoystickID *observed_gamepad_scan(int *count) {
    ++gamepad_scan_calls;
    return SDL_GetGamepads(count);
}
static unsigned rumble_calls;
static uint16_t last_rumble_low, last_rumble_high;
static uint32_t last_rumble_ms;
static bool observed_rumble(SDL_Gamepad *g, uint16_t low, uint16_t high, uint32_t duration_ms) {
    (void)g;
    ++rumble_calls;
    last_rumble_low=low;
    last_rumble_high=high;
    last_rumble_ms=duration_ms;
    return true;
}
#define SDL_GetGamepads observed_gamepad_scan
#define SDL_RumbleGamepad observed_rumble
#include "../src/runtime_pad.c"
#undef SDL_RumbleGamepad
#undef SDL_GetGamepads

static int capture, pointer_wanted;
int bbgpu_latency_enabled;
void bbgpu_latency_input_sample(void) {}
int bbgpu_overlay_captures_input(void) { return capture; }
void bbgpu_mouse_take(double *dx, double *dy, int *up, int *down) { *dx=*dy=0; *up=*down=0; }
int bbgpu_mouse_captured(void) { return 0; }
void bbgpu_mouse_look_enable(int enabled) { (void)enabled; }
void bbgpu_mouse_capture(void) {}
int bbgpu_camera_look(float yaw, float pitch) { (void)yaw; (void)pitch; return 0; }
void bbgpu_filter_pad(uint32_t *buttons, const uint8_t *sticks) { (void)buttons; (void)sticks; }
int bbgpu_pointer_wanted(void) { return pointer_wanted; }
/* The game's image is not mapped here: the mouse's auto-rotation hold leaves its code alone. */
int runtime_memory_low_info(uintptr_t address, int *prot, uintptr_t *end) { (void)address; (void)prot; (void)end; return 0; }
int bbgpu_video_active(void) { return 0; }
int bbgpu_world_active(void) { return 1; }
unsigned long long bbgpu_world_us(void) { return 0; }
int bbgpu_video_skip(void) { return 0; }
int bbgpu_free_camera(void) { return 0; }
void runtime_re_watch_tick(const void *pad_buffer, uint64_t reads) { (void)pad_buffer; (void)reads; }
uintptr_t runtime_libc_base;
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}

static void inject(const char *path, const char *tokens) {
    FILE *f=fopen(path,"w");
    assert(f);
    fputs(tokens,f);
    fclose(f);
    usleep(25000);
}

int main(void) {
    char path[]="/tmp/bbport-pad-test-XXXXXX";
    int fd=mkstemp(path);
    assert(fd>=0);
    close(fd);
    setenv("BB_PAD_FILE",path,1);
    /* bbport.ini controls: buttons moved, a trigger as a button and a button as a trigger. */
    char config[]="/tmp/bbport-pad-config-XXXXXX";
    int config_fd=mkstemp(config);
    assert(config_fd>=0);
    const char controls[]="upscaler=fsr3\npad.cross=b\npad.circle=a\npad.r2=rightshoulder\n"
                          "pad.r1=righttrigger\nkey.cross=X, Space\npad.bogus=a\n"
                          "key.l3=Left Ctrl+C, Keypad +\n";
    assert(write(config_fd,controls,sizeof(controls)-1)==(ssize_t)(sizeof(controls)-1));
    close(config_fd);
    setenv("BB_CONFIG",config,1);
    setenv("SDL_VIDEODRIVER","dummy",1);
    /* Only the virtual test controller is a gamepad, whatever is plugged in. */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT,"0x1d50/0x6189");
    assert(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMEPAD));
    /* The keyboard defaults: Escape the menu, R2 a Shift chord on the left button. */
    bind_defaults();
    assert(bindings[IN_OPTIONS].keys[0]==SDL_SCANCODE_ESCAPE && bindings[IN_OPTIONS].mods[0]<0);
    assert(bindings[IN_R2].keys[0]==MOUSE_KEY+SDL_BUTTON_LEFT && bindings[IN_R2].mods[0]==SDL_SCANCODE_LSHIFT);
    assert(bindings[IN_R1].keys[0]==MOUSE_KEY+SDL_BUTTON_LEFT && bindings[IN_R1].mods[0]<0);
    /* Dedicated menu actions must not leak combat shortcuts or Enter into play. */
    {
        bool keys[SDL_SCANCODE_COUNT]={0};
        PadData m={.timestamp=1000000,.left_x=128,.left_y=128,.right_x=128,.right_y=128};
        bindings[IN_CROSS].keys[bindings[IN_CROSS].key_count]=SDL_SCANCODE_RETURN;
        bindings[IN_CROSS].mods[bindings[IN_CROSS].key_count++]=-1; /* pre-port profile */
        keys[SDL_SCANCODE_RETURN]=true;
        apply_keyboard(&m,keys);
        assert(!m.buttons);
        pointer_wanted=1;
        apply_keyboard(&m,keys);
        assert(m.buttons==BTN_CROSS);
        memset(keys,0,sizeof keys);
        keys[SDL_SCANCODE_F]=true;
        m.buttons=0;
        apply_keyboard(&m,keys);
        assert(m.buttons==BTN_SQUARE); /* F does not confirm too. */
        memset(keys,0,sizeof keys);
        keys[SDL_SCANCODE_E]=keys[SDL_SCANCODE_Q]=keys[SDL_SCANCODE_TAB]=true;
        m.buttons=BTN_R1; /* controller buttons survive */
        apply_keyboard(&m,keys);
        assert(m.buttons==BTN_R1);
        memset(keys,0,sizeof keys);
        keys[SDL_SCANCODE_HOME]=keys[SDL_SCANCODE_END]=true;
        keys[SDL_SCANCODE_PAGEUP]=keys[SDL_SCANCODE_PAGEDOWN]=true;
        keys[SDL_SCANCODE_R]=true;
        m.buttons=0;
        apply_keyboard(&m,keys);
        assert(m.buttons==(BTN_L2|BTN_R2|BTN_L1|BTN_R1|BTN_TRIANGLE));
        assert(m.l2==255 && m.r2==255);
        bindings_ready=1;
        prompt_device=2;
        char label[32];
        const unsigned generation=runtime_pad_prompt_generation();
        assert(runtime_pad_prompt("r1",1,label,sizeof label)=='K' && !strcmp(label,"PgDn"));
        assert(runtime_pad_prompt("cross",0,label,sizeof label)=='K' && !strcmp(label,"Enter"));
        pointer_wanted=0;
        assert(runtime_pad_prompt_generation()!=generation);
        assert(runtime_pad_prompt("r1",1,label,sizeof label)=='M' && !strcmp(label,"Left"));
        bindings_ready=0;
    }
    /* Sprint turns keep full reach at 30/60/120 Hz; a one-axis reversal flips. */
    for (int rate=30;rate<=120;rate*=2) {
        KeyStick st={0};
        uint64_t now=1000000, step=1000000/rate;
        uint8_t x=128,y=128;
        for (int i=0;i<rate;++i,now+=step)
            key_stick(&st,now,1,0,1,0,1,1,&x,&y);
        assert(st.mag==1.0f);
        const float before=st.angle;
        key_stick(&st,now,0,1,1,0,1,1,&x,&y);
        assert(st.mag==1.0f && fabsf(st.angle-before)<(float)M_PI/2);
        now+=step;
        x=y=128;
        assert(!key_stick(&st,now,0,0,0,0,1,1,&x,&y));
        assert(x==128 && y==128 && st.mag==1.0f);
        now+=step;
        key_stick(&st,now,1,0,0,0,1,1,&x,&y);
        now+=step;
        key_stick(&st,now,0,1,0,0,1,1,&x,&y);
        assert(x==255 && y==128 && st.mag==1.0f);
        now+=200000;
        key_stick(&st,now,0,0,0,0,1,1,&x,&y);
        assert(st.mag==0.0f);
        now+=step;
        key_stick(&st,now,0,0,1,0,1,1,&x,&y);
        assert(st.mag>0.0f && st.mag<1.0f);
    }
    /* A chord on the keyboard: C alone is R3, Ctrl+C is L3 and not R3 too. */
    /* Last-input priority is optional, and must keep BBHOST's full-magnitude
     * sprint reversals instead of importing the fork's acceleration reset. */
    assert(key_opposites_last==0);
    key_opposites_last=1;
    for (int rate=30;rate<=120;rate*=2) {
        KeyStick st={0};
        uint64_t now=1000000,step=1000000/rate;
        uint8_t x=128,y=128;
        for (int i=0;i<12;++i,now+=step)
            key_stick(&st,now,1,0,0,0,1,1,&x,&y);
        assert(x==1 && y==128 && st.mag==1);
        key_stick(&st,now,1,1,0,0,1,1,&x,&y);
        assert(x==255 && y==128 && st.mag==1);
        now+=step;
        key_stick(&st,now,1,0,0,0,1,1,&x,&y);
        assert(x==1 && y==128 && st.mag==1);
        /* Poll ties and fresh presses after a complete release are neutral. */
        st=(KeyStick){0};x=y=128;
        assert(!key_stick(&st,now,1,1,1,1,1,1,&x,&y));
        assert(x==128 && y==128);
        /* Horizontal and vertical edges are independent. */
        assert(key_axis(&st,0,1,0)==-1);
        assert(key_axis(&st,1,0,1)==1);
        assert(key_axis(&st,0,1,1)==1);
        assert(key_axis(&st,1,1,1)==-1);
        assert(key_axis(&st,0,1,0)==-1);
        assert(key_axis(&st,1,0,1)==1);
        /* Camera keeps its own neutral opposing-key policy. */
        st=(KeyStick){0};
        for (int i=0;i<12;++i,now+=step)
            key_stick(&st,now,1,0,0,0,0,0,&x,&y);
        assert(st.mag==1);
        key_stick(&st,now,1,1,0,0,0,0,&x,&y);
        assert(st.mag<1);
    }
    /* Configuration survives normal binding loads, but unknown values must
     * not accidentally enable a different input policy. */
    FILE *policy=fopen(config,"a");assert(policy);
    fputs("key_opposites=last\n",policy);fclose(policy);
    load_bindings();assert(key_opposites_last==1);
    policy=fopen(config,"a");assert(policy);
    fputs("key_opposites=last_typo\n",policy);fclose(policy);
    load_bindings();assert(key_opposites_last==0);

    /* A chord on the keyboard: C alone is R3, Ctrl+C is L3 and not R3 too. */
    load_bindings();
    assert(bindings[IN_L3].key_count==2 && bindings[IN_L3].keys[0]==SDL_SCANCODE_C &&
           bindings[IN_L3].mods[0]==SDL_SCANCODE_LCTRL && bindings[IN_L3].keys[1]==SDL_SCANCODE_KP_PLUS &&
           bindings[IN_L3].mods[1]<0);
    {
        bool keys[SDL_SCANCODE_COUNT]={0};
        keys[SDL_SCANCODE_C]=true;
        assert(key_down(keys,IN_R3) && !key_down(keys,IN_L3));
        keys[SDL_SCANCODE_LCTRL]=true;
        assert(key_down(keys,IN_L3) && !key_down(keys,IN_R3));
    }
    assert(pad_init()==0 && pad_open(1,0,0,NULL)==1);
    PadData data;
    inject(path,"cross l3 touchpad_left");
    assert(pad_read_state(1,&data)==0);
    assert((data.buttons & (BTN_CROSS|BTN_L3|BTN_TOUCHPAD))==(BTN_CROSS|BTN_L3|BTN_TOUCHPAD));
    /* A new touch gets a new id (1..127), as from a DualShock 4: the game ignores id 0. */
    assert(data.touch_count==1 && data.touches[0].x==480 && data.touches[0].y==471 && data.touches[0].id==1);
    inject(path,"touchpad_right");
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==1440);
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0 && data.touch_count==0);

    /* With no controller, repeated game reads must not enumerate every time.
     * Hotplug discovery below must still succeed within the promised second. */
    assert(!gamepad);
    gamepad_scan_calls=0;
    for (int i=0;i<1000;++i) assert(pad_read_state(1,&data)==0);
    assert(gamepad_scan_calls<=1);
    SDL_VirtualJoystickTouchpadDesc touch={.nfingers=2};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;
    desc.axis_mask=(1u<<SDL_GAMEPAD_AXIS_COUNT)-1;
    desc.name="bbport test controller";
    desc.vendor_id=0x1d50;
    desc.product_id=0x6189;
    desc.ntouchpads=1;
    desc.touchpads=&touch;
    SDL_JoystickID id=SDL_AttachVirtualJoystick(&desc);
    assert(id!=0);
    SDL_Joystick *joystick=SDL_OpenJoystick(id);
    assert(joystick);
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,true,0.75f,0.5f,1.0f));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,true,0.25f,1.0f,1.0f));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,true));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    for (int i=0;i<120 && !gamepad;++i) {
        assert(pad_read_state(1,&data)==0);
        if (!gamepad) SDL_Delay(10);
    }
    assert(gamepad && data.touch_count==2 && (data.buttons & BTN_TOUCHPAD));
    assert(data.touches[0].x==1439 && data.touches[0].y==471 && data.touches[0].id==2);
    assert(data.touches[1].x==480 && data.touches[1].y==942 && data.touches[1].id==3);
    capture=1;
    assert(pad_read_state(1,&data)==0 && data.touch_count==0 && data.buttons==0);
    capture=0;
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,false,0,0,0));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,false,0,0,0));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==480);
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,false));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_EAST,true));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,true));
    assert(SDL_SetJoystickVirtualAxis(joystick,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,32767));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0);
    assert(data.buttons==(BTN_CROSS|BTN_R2|BTN_R1) && data.r2==255);
    assert(bindings[IN_CROSS].key_count==2 && bindings[IN_CROSS].keys[0]==SDL_SCANCODE_X &&
           bindings[IN_CROSS].keys[1]==SDL_SCANCODE_SPACE);

    /* Vibration: duplicate pad_open refused; large/small motor order preserved; idle plugged-in
     * gamepad stays quiet while keyboard+mouse is active (independent of prompt_forced). */
    assert(pad_open(1,0,0,NULL)==ERR_ALREADY_OPENED);
    assert(pad_vibration(1,NULL)==ERR_INVALID_ARG);
    assert(pad_vibration(99,(const uint8_t[2]){10,20})==ERR_INVALID_HANDLE);
    rumble_calls=0;
    /* Active gamepad vibrates with largeMotor -> low, smallMotor -> high. */
    assert(input_is_kb_mouse==0 && last_pad_input_us>0);
    const uint8_t motors[2]={100,200};
    assert(pad_vibration(1,motors)==0);
    assert(rumble_calls==1 && last_rumble_low==100*257 && last_rumble_high==200*257 && last_rumble_ms==1000);
    /* Brief keyboard/mouse bump (<10 s since last pad input) keeps gamepad vibration active. */
    input_is_kb_mouse=1;
    last_pad_input_us=now_us()-2000000;
    assert(pad_vibration(1,motors)==0);
    assert(rumble_calls==2 && last_rumble_low==100*257 && last_rumble_high==200*257);
    /* Idle >= 10 s under KB+mouse (even when prompt_forced forces PlayStation icons): stops
     * active rumble once with (0, 0, 0), then suppresses further non-zero rumble calls. */
    prompt_forced=0;
    last_pad_input_us=now_us()-PAD_IDLE_RUMBLE_US-1000;
    assert(pad_vibration(1,motors)==0);
    assert(rumble_calls==3 && last_rumble_low==0 && last_rumble_high==0 && last_rumble_ms==0);
    assert(pad_vibration(1,motors)==0);
    assert(rumble_calls==3);
    /* Untouched plugged-in gamepad (last_pad_input_us == 0) with KB+mouse active: never rumbles. */
    last_pad_input_us=0;
    assert(pad_vibration(1,motors)==0);
    assert(rumble_calls==3);
    /* Explicit zero vibration still passes through cleanly. */
    const uint8_t stop_motors[2]={0,0};
    assert(pad_vibration(1,stop_motors)==0);
    assert(rumble_calls==4 && last_rumble_low==0 && last_rumble_high==0);
    /* Resuming gamepad input immediately re-enables vibration (even if prompt_forced == 2). */
    prompt_forced=2;
    assert(pad_read_state(1,&data)==0); /* virtual pad buttons still held -> pad_active == 1 */
    assert(input_is_kb_mouse==0 && last_pad_input_us>0);
    assert(pad_vibration(1,motors)==0);
    assert(rumble_calls==5 && last_rumble_low==100*257 && last_rumble_high==200*257);
    prompt_forced=-1;

    SDL_CloseJoystick(joystick);
    if (gamepad) SDL_CloseGamepad(gamepad);
    gamepad=NULL;
    assert(SDL_DetachVirtualJoystick(id));
    SDL_Quit();
    unlink(path);
    unlink(config);
    /* Mouse: names, the look stick's speed-to-deflection at two frame rates, the wheel's presses. */
    assert(key_from_name("Mouse Left")==MOUSE_KEY+SDL_BUTTON_LEFT && key_from_name("wheel down")==MOUSE_WHEEL_DOWN);
    for (int rate=60;rate<=240;rate*=4) {
        PadData m; memset(&m,0,sizeof m);
        look_x=look_y=0; look_last_us=1;
        const uint64_t step=1000000/rate;
        for (int i=1;i<=rate;++i) { /* 500 pixels/s to the right for a second */
            m.right_x=m.right_y=128;
            apply_mouse_look(&m,500.0/rate,0,1+i*step,1);
        }
        assert(m.right_x>=128+16+50 && m.right_x<=128+16+62 && m.right_y==128);
        m.right_x=128;
        apply_mouse_look(&m,0,0,1+(rate+60)*step,1); /* still: back to the pad's stick */
        for (int i=0;i<20;++i) apply_mouse_look(&m,0,0,1+(rate+61+i)*step,1);
        assert(m.right_x==128);
    }
    mouse_wheel_step(1000000,0,2);
    assert(wheel_phase[1]==1 && mouse_key_down(MOUSE_WHEEL_DOWN));
    mouse_wheel_step(1070000,0,0);
    assert(!mouse_key_down(MOUSE_WHEEL_DOWN));
    mouse_wheel_step(1140000,0,0);
    assert(mouse_key_down(MOUSE_WHEEL_DOWN) && wheel_pending[1]==0);
    puts("PASS: pad ABI, debug camera chord, left/right clicks, SDL touch coordinates, overlay capture, controls, mouse");
}
