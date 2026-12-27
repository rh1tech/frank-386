/* Frank input ABI, based on the public fk.h of frank-dev
 * (Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>).
 * The keyboard and mouse taps run on core0 before AT packet encoding.
 * DOS continues to receive the same input and retains its own BIOS ring.
 */
#include <pico.h>
#include "frank_input.h"
#if defined(PICO_RP2350) && PICO_RP2350
#include <stdbool.h>
#include <stddef.h>
#include <limits.h>
#include <string.h>
#include "board_config.h"
#include "config_save.h"
#ifdef NESPAD_GPIO_CLK
#include "nespad.h"
#endif
#ifdef USB_HID_ENABLED
#include "usbgamepad.h"
#endif

extern uint32_t arm_elf_yield(void);
extern bool terminate_requested(void);

enum { FK_UP=0x110000, FK_DOWN, FK_LEFT, FK_RIGHT, FK_HOME, FK_END,
       FK_PGUP, FK_PGDN, FK_INS, FK_DEL, FK_F1, FK_F2, FK_F3, FK_F4,
       FK_F5, FK_F6, FK_F7, FK_F8, FK_F9, FK_F10, FK_F11, FK_F12,
       FK_BREAK, FK_PRTSC };
enum { MOD_SHIFT=1, MOD_CTRL=2, MOD_ALT=4, MOD_GUI=8 };
typedef struct { uint32_t code; uint8_t mods, hid, pad[2]; } FrankKey;
typedef struct { uint8_t hid, down, mods, pad; } FrankKeyEvent;
_Static_assert(sizeof(FrankKey)==8 && offsetof(FrankKey,hid)==5,"Frank key ABI");
_Static_assert(sizeof(FrankKeyEvent)==4,"Frank raw key ABI");

#define RAW_COUNT 64u
typedef struct {
    FrankKeyEvent raw[RAW_COUNT];
    unsigned head, tail;
    int dx, dy, wheel;
    unsigned buttons;
    bool mouse_changed, break_seen, pause_pending, print_pending, raw_used;
    uint8_t pause_mods, print_mods;
} FrankInput;
static FrankInput *active;
/* Physical key state survives process changes and raw queue overflow.
 * Six most recent non-modifier HID usages, oldest first (PicoMite ABI). */
static uint8_t held_mods, held_keys[6];
static unsigned mouse_buttons;

static uint8_t mods(void)
{
    return ((held_mods&0x22u)?MOD_SHIFT:0) | ((held_mods&0x11u)?MOD_CTRL:0) |
           ((held_mods&0x44u)?MOD_ALT:0) | ((held_mods&0x88u)?MOD_GUI:0);
}
/* Inverse of the existing PS/2 and USB hid_to_linux_keycode maps. */
static const uint8_t linux_to_hid[128]={
    [1]=0x29,[2]=0x1e,[3]=0x1f,[4]=0x20,[5]=0x21,[6]=0x22,[7]=0x23,
    [8]=0x24,[9]=0x25,[10]=0x26,[11]=0x27,[12]=0x2d,[13]=0x2e,
    [14]=0x2a,[15]=0x2b,[16]=0x14,[17]=0x1a,[18]=0x08,[19]=0x15,
    [20]=0x17,[21]=0x1c,[22]=0x18,[23]=0x0c,[24]=0x12,[25]=0x13,
    [26]=0x2f,[27]=0x30,[28]=0x28,[29]=0xe0,[30]=0x04,[31]=0x16,
    [32]=0x07,[33]=0x09,[34]=0x0a,[35]=0x0b,[36]=0x0d,[37]=0x0e,
    [38]=0x0f,[39]=0x33,[40]=0x34,[41]=0x35,[42]=0xe1,[43]=0x31,
    [44]=0x1d,[45]=0x1b,[46]=0x06,[47]=0x19,[48]=0x05,[49]=0x11,
    [50]=0x10,[51]=0x36,[52]=0x37,[53]=0x38,[54]=0xe5,[55]=0x55,
    [56]=0xe2,[57]=0x2c,[58]=0x39,[59]=0x3a,[60]=0x3b,[61]=0x3c,
    [62]=0x3d,[63]=0x3e,[64]=0x3f,[65]=0x40,[66]=0x41,[67]=0x42,
    [68]=0x43,[69]=0x53,[70]=0x47,[71]=0x5f,[72]=0x60,[73]=0x61,
    [74]=0x56,[75]=0x5c,[76]=0x5d,[77]=0x5e,[78]=0x57,[79]=0x59,
    [80]=0x5a,[81]=0x5b,[82]=0x62,[83]=0x63,[87]=0x44,[88]=0x45,
    [96]=0x58,[97]=0xe4,[98]=0x54,[99]=0x46,[100]=0xe6,
    [102]=0x4a,[103]=0x52,[104]=0x4b,[105]=0x50,[106]=0x4f,
    [107]=0x4d,[108]=0x51,[109]=0x4e,[110]=0x49,[111]=0x4c,
    [119]=0x48,[125]=0xe3,[126]=0xe7,[127]=0x65
};
static uint8_t hid_from_linux(int code)
{
    if ((unsigned)code < sizeof linux_to_hid) return linux_to_hid[code];
    /* Explicit E0 set-1 injection is also accepted by ps2_put_keycode. */
    switch (code) {
    case 0xe01c:return 0x58; case 0xe01d:return 0xe4;
    case 0xe035:return 0x54; case 0xe038:return 0xe6;
    case 0xe047:return 0x4a; case 0xe048:return 0x52;
    case 0xe049:return 0x4b; case 0xe04b:return 0x50;
    case 0xe04d:return 0x4f; case 0xe04f:return 0x4d;
    case 0xe050:return 0x51; case 0xe051:return 0x4e;
    case 0xe052:return 0x49; case 0xe053:return 0x4c;
    case 0xe05b:return 0xe3; case 0xe05c:return 0xe7;
    case 0xe05d:return 0x65;
    default:return 0;
    }
}
void frank_input_key(int down,int linux_keycode)
{
    uint8_t hid=hid_from_linux(linux_keycode);
    if (!hid) return;
    if (hid>=0xe0 && hid<=0xe7) {
        uint8_t bit=(uint8_t)(1u<<(hid-0xe0));
        if (down) held_mods|=bit; else held_mods&=(uint8_t)~bit;
    } else {
        unsigned i=0;
        while (i<6 && held_keys[i]!=hid) ++i;
        if (i<6) {
            memmove(held_keys+i,held_keys+i+1,5-i);
            held_keys[5]=0;
        }
        if (down) {
            i=0;
            while (i<6 && held_keys[i]) ++i;
            if (i==6) {memmove(held_keys,held_keys+1,5);i=5;}
            held_keys[i]=hid;
        }
    }
    FrankInput *ctx=active;
    if (!ctx) return;
    uint8_t m=mods();
    if (down && ((hid==0x06 && (m&MOD_CTRL) && !(m&MOD_ALT)) ||
                 (hid==0x48 && (m&MOD_CTRL)))) ctx->break_seen=true;
    /* Pause/PrintScreen do not normally enter the AT BIOS cooked ring. */
    if (down && hid==0x48 && !(m&MOD_CTRL)) {
        ctx->pause_pending=true; ctx->pause_mods=m;
    }
    if (down && hid==0x46) { ctx->print_pending=true; ctx->print_mods=m; }
    if (ctx->head-ctx->tail>=RAW_COUNT) ++ctx->tail;
    ctx->raw[ctx->head++&(RAW_COUNT-1u)]=(FrankKeyEvent){hid,down!=0,m,0};
}
static int sat_add(int a,int b)
{
    if (b>0 && a>INT_MAX-b) return INT_MAX;
    if (b<0 && a<INT_MIN-b) return INT_MIN;
    return a+b;
}
void frank_input_mouse(int dx,int dy,int wheel,int buttons)
{
    unsigned b=(unsigned)buttons&7u;
    FrankInput *ctx=active;
    if (ctx) {
        ctx->dx=sat_add(ctx->dx,dx); ctx->dy=sat_add(ctx->dy,dy);
        ctx->wheel=sat_add(ctx->wheel,wheel);
        ctx->mouse_changed|=dx!=0 || dy!=0 || wheel!=0 || b!=ctx->buttons;
        ctx->buttons=b;
    }
    mouse_buttons=b;
}
static int fk_key_event(FrankKeyEvent *e)
{
    if (!active) return 0;
    (void)arm_elf_yield();
    active->raw_used=true;
    if (terminate_requested() || active->head==active->tail) return 0;
    FrankKeyEvent item=active->raw[active->tail++&(RAW_COUNT-1u)];
    if (e) *e=item;
    return 1;
}
/* Translate BIOS cooked keys, keeping FDOS's stdin ring authoritative.
 * The BIOS reports modifiers at read time, except encoded function-key
 * variants and Ctrl/Alt letters, which let us recover the modifier. */
static bool decode_bios(uint16_t ax,uint8_t flags,FrankKey *out)
{
    unsigned scan=ax>>8, ch=ax&255u;
    uint8_t m=((flags&3u)?MOD_SHIFT:0)|((flags&4u)?MOD_CTRL:0)|
              ((flags&8u)?MOD_ALT:0)|(mods()&MOD_GUI);
    uint8_t hid=hid_from_linux((int)scan);
    uint32_t code=ch;
    if (ax==0) { code=FK_BREAK; hid=0x48; m|=MOD_CTRL; }
    else if (scan==0xe0 && (ch==13 || ch=='/')) hid=ch==13?0x58:0x54;
    else if (ch==0 || ch==0xe0) {
        unsigned f=12;
        if (scan>=0x3b && scan<=0x44) f=scan-0x3b;
        else if (scan>=0x54 && scan<=0x5d) { f=scan-0x54; m|=MOD_SHIFT; }
        else if (scan>=0x5e && scan<=0x67) { f=scan-0x5e; m|=MOD_CTRL; }
        else if (scan>=0x68 && scan<=0x71) { f=scan-0x68; m|=MOD_ALT; }
        else if (scan>=0x85 && scan<=0x8c) {
            f=10+((scan-0x85)&1u);
            if(scan>=0x8b)m|=MOD_ALT;else if(scan>=0x89)m|=MOD_CTRL;else if(scan>=0x87)m|=MOD_SHIFT;
        }
        if(f<12) { code=FK_F1+f; hid=(uint8_t)(0x3a+f); }
        else switch(scan) {
        case 0x48:code=FK_UP;hid=0x52;break;
        case 0x50:code=FK_DOWN;hid=0x51;break;
        case 0x4b:code=FK_LEFT;hid=0x50;break;
        case 0x4d:code=FK_RIGHT;hid=0x4f;break;
        case 0x47:code=FK_HOME;hid=0x4a;break;
        case 0x4f:code=FK_END;hid=0x4d;break;
        case 0x49:code=FK_PGUP;hid=0x4b;break;
        case 0x51:code=FK_PGDN;hid=0x4e;break;
        case 0x52:code=FK_INS;hid=0x49;break;
        case 0x53:code=FK_DEL;hid=0x4c;break;
        default:
            if(hid>=4 && hid<=0x1d) { code='a'+hid-4; m|=MOD_ALT; }
            else return false;
        }
    } else if (hid>=4 && hid<=0x1d) {
        unsigned letter=hid-4;
        if (ch==letter+1) m|=MOD_CTRL;
        if (m&(MOD_CTRL|MOD_ALT)) code='a'+letter;
    }
    *out=(FrankKey){code,m,hid,{0,0}};
    return true;
}
static int fk_key_get(FrankKey *k)
{
    if (!active) return 0;
    (void)arm_elf_yield();
    if (terminate_requested()) return 0;
    FrankKey item;
    uint16_t ax; uint8_t flags;
    for (unsigned n=0;n<64 && frank_bios_key_poll(&ax,&flags);++n) {
        if(decode_bios(ax,flags,&item)) { if(k)*k=item;return 1; }
    }
    if(active->pause_pending) {
        active->pause_pending=false;
        item=(FrankKey){FK_BREAK,active->pause_mods,0x48,{0,0}};
    } else if(active->print_pending) {
        active->print_pending=false;
        item=(FrankKey){FK_PRTSC,active->print_mods,0x46,{0,0}};
    } else return 0;
    if(k)*k=item;
    return 1;
}
static void fk_key_wait(FrankKey *k)
{
    if(k)*k=(FrankKey){0};
    while(active && !terminate_requested()) if(fk_key_get(k))return;
}
static int fk_break_requested(void)
{
    if(active) (void)arm_elf_yield();
    bool seen=active && active->break_seen;
    if(active)active->break_seen=false;
    return seen || terminate_requested();
}
static int fk_mouse(int *dx,int *dy,int *wheel,int *buttons)
{
    if(active)(void)arm_elf_yield();
    FrankInput *ctx=active;
    if(dx)*dx=ctx?ctx->dx:0;
    if(dy)*dy=ctx?ctx->dy:0;
    if(wheel)*wheel=ctx?ctx->wheel:0;
    if(buttons)*buttons=ctx?(int)ctx->buttons:0;
    if(!ctx)return 0;
    bool changed=ctx->mouse_changed;
    ctx->dx=ctx->dy=ctx->wheel=0;ctx->mouse_changed=false;
    return changed;
}
#ifdef NESPAD_GPIO_CLK
static unsigned nes_mask(uint32_t s)
{
    /* Same mapping as frank-sdk's nes_to_pad(). */
    unsigned p=0;
    if(s&DPAD_UP)p|=0x0001;
    if(s&DPAD_DOWN)p|=0x0002;
    if(s&DPAD_LEFT)p|=0x0004;
    if(s&DPAD_RIGHT)p|=0x0008;
    if(s&DPAD_B)p|=0x0010;
    if(s&DPAD_A)p|=0x0020;
    if(s&DPAD_Y)p|=0x0040;
    if(s&DPAD_X)p|=0x0080;
    if(s&DPAD_LT)p|=0x0100;
    if(s&DPAD_RT)p|=0x0200;
    if(s&DPAD_START)p|=0x1000;
    if(s&DPAD_SELECT)p|=0x2000;
    return p;
}
#endif
static unsigned read_pad(int n,bool *present)
{
    if (present) *present=false;
    if(!active || (unsigned)n>1u)return 0;
    (void)arm_elf_yield();
    unsigned result=0;
#ifdef NESPAD_GPIO_CLK
    if(config_get_nes_joystick()) {
        result=nes_mask(n?nespad_state2:nespad_state);
        /* The NES bus has no connection-detect signal. */
        if(present)*present=true;
    }
#endif
#ifdef USB_HID_ENABLED
    uint8_t dpad; uint16_t buttons;
    if(config_get_usb_joystick() && usbgamepad_get_full((unsigned)n,&dpad,&buttons)) {
        result|=(dpad&15u)|((buttons&0x3fu)<<4)|((buttons&0xc0u)<<6);
        if(present)*present=true;
    }
#endif
    return result;
}
static unsigned fk_pad(int n) { return read_pad(n,NULL); }

/* PicoMite APP input ABI, following frank-dev ab53dbd5 src/app/app.c.
 * Snapshot the physical state; never consume the raw or BIOS event queues. */
int frank_input_app_keys_raw(uint8_t report[8])
{
    memset(report,0,8);
    if (!active) return 0;
    (void)arm_elf_yield();
    active->raw_used=true;
    if (terminate_requested()) return 0;
    report[0]=held_mods;
    int n=0;
    while (n<6 && held_keys[n]) {report[n+2]=held_keys[n];++n;}
    return n;
}

static int app_keycode(uint8_t u,bool shift)
{
    static const char num[]="1!2@3#4$5%6^7&8*9(0)";
    static const char sym[]="-_=+[{]}\\|??;:'\"`~,<.>/?";
    if (u>=4 && u<=0x1d) return (shift?'A':'a')+u-4;
    if (u>=0x1e && u<=0x27) return num[(u-0x1e)*2+shift];
    if (u>=0x2d && u<=0x38 && u!=0x32) return sym[(u-0x2d)*2+shift];
    if (u>=0x3a && u<=0x45) return 0x91+u-0x3a;
    if (u>=0x59 && u<=0x61) return '1'+u-0x59;
    switch (u) {
    case 0x28:case 0x58:return 13;
    case 0x29:return 27;case 0x2a:return 8;case 0x2b:return 9;case 0x2c:return ' ';
    case 0x46:return 0x9d;
    case 0x49:return 0x84;case 0x4a:return 0x86;case 0x4b:return 0x88;
    case 0x4c:return 0x7f;case 0x4d:return 0x87;case 0x4e:return 0x89;
    case 0x4f:return 0x83;case 0x50:return 0x82;case 0x51:return 0x81;case 0x52:return 0x80;
    case 0x54:return '/';case 0x55:return '*';case 0x56:return '-';case 0x57:return '+';
    case 0x62:return '0';case 0x63:return '.';
    default:return 0;
    }
}
int frank_input_app_keys_held(int keys[7])
{
    uint8_t report[8];
    int count=frank_input_app_keys_raw(report),n=0;
    uint8_t m=report[0];
    memset(keys,0,7*sizeof(*keys));
    while (count) {
        int c=app_keycode(report[1+count--],(m&0x22u)!=0);
        if(c)keys[n++]=c;
    }
    keys[6]=((m&1u)?2:0)|((m&2u)?8:0)|((m&4u)?1:0)|((m&8u)?4:0)|
            ((m&16u)?32:0)|((m&32u)?128:0)|((m&64u)?16:0)|((m&128u)?64:0);
    return n;
}
int frank_input_app_gamepad(int n,int *lx,int *ly)
{
    if (n<1 || n>2) return -1;
    bool present;
    unsigned p=read_pad(n-1,&present);
    if (!present || terminate_requested()) return -1;
    /* Frank canonical U/D/L/R, south/east/west/north, L1/R1,
     * start/select -> MMBasic DEVICE(GAMEPAD n,B). Digital pads only. */
    static const uint16_t map[14]={128,32,256,64,8192,2048,4096,1024,
        16,1,0,0,2,8};
    int result=0;
    for (unsigned i=0;i<14;++i) if(p&(1u<<i))result|=map[i];
    if(lx)*lx=128;
    if(ly)*ly=128;
    return result;
}
int frank_input_app_gamepad_axes(int n,int v[6])
{
    int result=frank_input_app_gamepad(n,NULL,NULL);
    if(result>=0 && v) {v[0]=v[1]=v[2]=v[3]=128;v[4]=v[5]=0;}
    return result;
}
int frank_input_run(int (*body)(void *),void *opaque)
{
    FrankInput ctx={0};
    ctx.buttons=mouse_buttons;
    FrankInput *saved=active;active=&ctx;
    int rc=body(opaque);
    /* A raw-only game leaves the BIOS cooked ring unread. Do not type its
       gameplay keys into the parent shell. Console-only runs keep typeahead. */
    if(ctx.raw_used && !terminate_requested())frank_bios_key_flush();
    active=saved;
    if(saved) { saved->buttons=mouse_buttons; }
    return rc;
}
#define X(n,f) {n,(void *)(f)}
static const struct { const char *name; void *addr; } exports[]={
    X("fk_key_get",fk_key_get),X("fk_key_wait",fk_key_wait),
    X("fk_key_event",fk_key_event),X("fk_break_requested",fk_break_requested),
    X("fk_mouse",fk_mouse),X("fk_pad",fk_pad),
};
#undef X
uintptr_t frank_input_lookup(const char *name)
{
    if(name)for(size_t i=0;i<sizeof exports/sizeof exports[0];++i)
        if(!strcmp(name,exports[i].name))return (uintptr_t)exports[i].addr;
    return 0;
}
#else
uintptr_t frank_input_lookup(const char *name) { (void)name;return 0; }
int frank_input_run(int (*body)(void *),void *opaque) { return body(opaque); }
void frank_input_key(int down,int code) { (void)down;(void)code; }
void frank_input_mouse(int dx,int dy,int wheel,int buttons) { (void)dx;(void)dy;(void)wheel;(void)buttons; }
#endif
