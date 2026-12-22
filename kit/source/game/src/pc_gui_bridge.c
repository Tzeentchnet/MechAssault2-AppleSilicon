/* Calls into the original GoGui implementation, always on its guest thread. */
#include "recomp/gen/recomp_types.h"
#include "recomp/gen/recomp_funcs.h"
#include "pc_settings.h"
#include "pc_lang.h"
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <wchar.h>
#define eax g_eax
#define ecx g_ecx
#define edx g_edx
#define ebx g_ebx
#define esi g_esi
#define edi g_edi
#define esp g_esp

typedef struct GuiRegisters {
    uint32_t a,c,d,b,s,i,sp,bp,seh;
    RecompXmm x[8];double fp[8];int top;
    uint16_t fp_control,fp_cc;int fp_cmp,df;
} GuiRegisters;
static GuiRegisters save_registers(void) {
    GuiRegisters r={eax,ecx,edx,ebx,esi,edi,esp,g_ebp,g_seh_ebp,
        {g_xmm0,g_xmm1,g_xmm2,g_xmm3,g_xmm4,g_xmm5,g_xmm6,g_xmm7},{0},g_fp_top};
    memcpy(r.fp,g_fp_stack,sizeof(r.fp));r.fp_control=g_fp_control_word;r.fp_cc=g_fp_cc;r.fp_cmp=g_fp_cmp;r.df=g_df;return r;
}
static void restore_registers(GuiRegisters *r) {
    eax=r->a;ecx=r->c;edx=r->d;ebx=r->b;esi=r->s;edi=r->i;esp=r->sp;
    g_ebp=r->bp;g_seh_ebp=r->seh;
    g_xmm0=r->x[0];g_xmm1=r->x[1];g_xmm2=r->x[2];g_xmm3=r->x[3];
    g_xmm4=r->x[4];g_xmm5=r->x[5];g_xmm6=r->x[6];g_xmm7=r->x[7];
    memcpy(g_fp_stack,r->fp,sizeof(r->fp));g_fp_top=r->top;
    g_fp_control_word=r->fp_control;g_fp_cc=r->fp_cc;g_fp_cmp=r->fp_cmp;g_df=r->df;
}
uint32_t ma2_gui_find(uint32_t form,uint32_t action) {
    if(!form)return 0;
    GuiRegisters r=save_registers();ecx=form;edx=action;
    PUSH32(esp,0x001FBBDB);RECOMP_ABI_CALL(0x001CAA80,sub_001CAA80);
    uint32_t result=eax;restore_registers(&r);return result;
}
static uint32_t dialog_form(uint32_t handle){
    uint32_t begin=MEM32(0x5240D0),end=MEM32(0x5240D4);
    if(end<begin||end-begin>4096)return 0;
    if(!handle&&end>begin)return MEM32(MEM32(end-4)+4);
    for(uint32_t p=begin;p<end;p+=4){uint32_t d=MEM32(p);if(d&&MEM32(d)==handle)return MEM32(d+4);}
    return 0;
}
void ma2_gui_text(uint32_t widget,uint32_t text) {
    if(!widget||!text)return;
    GuiRegisters r=save_registers();esi=widget;PUSH32(esp,text);
    PUSH32(esp,0x001FBBE0);RECOMP_ABI_CALL(0x001FF864,sub_001FF864);
    restore_registers(&r);
}
void ma2_gui_slider(uint32_t widget,float value) {
    if(!widget)return;
    GuiRegisters r=save_registers();ecx=widget;PUSH32(esp,0);MEMF(esp)=value;
    PUSH32(esp,0x002201C8);RECOMP_ABI_CALL(0x00217B30,sub_00217B30);
    restore_registers(&r);
}
uint32_t ma2_gui_dialog(uint32_t title,uint32_t message) {
    GuiRegisters r=save_registers();PUSH32(esp,0);PUSH32(esp,0x4010);
    eax=title;ecx=message;
    PUSH32(esp,0x001F35F5);RECOMP_ABI_CALL(0x001FB975,sub_001FB975);
    uint32_t result=eax;restore_registers(&r);
    uint32_t form=dialog_form(result);
    ma2_gui_text(ma2_gui_find(form,0x466),ma2_pc_wide(ma2_text(MA2_T_EXIT_ITEM)));
    return result;
}
uint32_t ma2_gui_dialog_result(uint32_t dialog) {
    GuiRegisters r=save_registers();PUSH32(esp,dialog);
    PUSH32(esp,0x001F4ED1);RECOMP_ABI_CALL(0x001FBB86,sub_001FBB86);
    uint32_t result=eax;restore_registers(&r);return result;
}
void ma2_gui_volume(uint32_t object,unsigned channel,unsigned value) {
    static const uint32_t channels[]={0x1FFFD,0x1FFFF,0x1FFFE};
    if(channel>=3)return;
    GuiRegisters r=save_registers();esi=value;
    PUSH32(esp,channels[channel]);PUSH32(esp,MEM32(object+0x64));
    PUSH32(esp,0x0022031C);RECOMP_ABI_CALL(0x000BC270,sub_000BC270);
    restore_registers(&r);
}
static int valid_widget(uint32_t w){return w>=0x10000&&w<0x03FFF000;}
/* Native rows are inversion, vibration. Retail +76 controls pitch (profile
 * bit 0); +75 controls vibration (bit 1). Keep the guest's axis convention. */
static const uint8_t controller_option_offsets[2]={0x76,0x75};
int ma2_gui_controller_option(uint32_t object,unsigned option){
    return valid_widget(object)&&option<2 ? MEM8(object+controller_option_offsets[option])!=0 : 0;
}
void ma2_gui_controller_set(uint32_t object,unsigned option,int enabled){
    if(valid_widget(object)&&option<2)MEM8(object+controller_option_offsets[option])=enabled!=0;
}
void ma2_gui_controller_commit(uint32_t object){
    /* In-mission Controls applies +76 to the active camera before its base
     * handler saves the profile. Lobby Controls uses only the base handler. */
    if(!valid_widget(object))return;
    GuiRegisters r=save_registers();ecx=object;PUSH32(esp,0);
    PUSH32(esp,0x001FCD00);
    if(MEM32(object)==0x48BF20)RECOMP_ABI_CALL(0x00223DBC,sub_00223DBC);
    else RECOMP_ABI_CALL(0x0021F989,sub_0021F989);
    restore_registers(&r);
}
void ma2_gui_volume_commit(uint32_t object){
    /* Preserve the retail profile serialization and its rollback snapshot. */
    GuiRegisters r=save_registers();ecx=object;PUSH32(esp,0);
    PUSH32(esp,0x001FCD00);RECOMP_ABI_CALL(0x0022021C,sub_0022021C);
    restore_registers(&r);
}
static void widget_rect(uint32_t widget,float rect[4]) {
    GuiRegisters r=save_registers();esp-=16;uint32_t address=esp;
    PUSH32(esp,address);PUSH32(esp,widget);
    PUSH32(esp,0x001FF971);RECOMP_ABI_CALL(0x00201B61,sub_00201B61);
    memcpy(rect,(void *)(g_xbox_mem_offset+address),16);restore_registers(&r);
}
static void inspect_widget(uint32_t w,int depth){
    if(!valid_widget(w)||depth>4)return;
    float r[4];widget_rect(w,r);
    fprintf(stderr,"[PC-RECT] depth=%d id=%u action=%u xywh=%d,%d,%d,%d rect=%.4f,%.4f,%.4f,%.4f policy=%u\n",depth,
        MEM32(w+0x6C),MEM32(w+0x70),SMEM32(w+0x4C),SMEM32(w+0x50),SMEM32(w+0x54),SMEM32(w+0x58),r[0],r[1],r[2],r[3],MEM32(w+0x80));
    for(uint32_t c=MEM32(w+0x1C);valid_widget(c);c=MEM32(c+0x18))inspect_widget(c,depth+1);
}
void ma2_gui_inspect(uint32_t form){if(form&&getenv("RECOMP_MENU_TRACE"))inspect_widget(MEM32(form+0x38),0);}
static uint32_t widget_hit(uint32_t widget,float x,float y,int depth) {
    if(!valid_widget(widget)||depth>40)return 0;
    unsigned flags=MEM32(widget+0x74);
    if(!(flags&2))return 0;
    uint32_t text_id=MEM32(widget+0xE8);
    if(text_id>=0x70010000&&text_id<0x70010006){
        /* A footer's text is a child of its key label. Both rectangles are
         * clickable, without replacing the menu's selected campaign/item. */
        static const unsigned buttons[]={0,1,2,3,5,4};
        float r[4];widget_rect(widget,r);
        if(x>=r[0]&&x<r[0]+r[2]&&y>=r[1]&&y<r[1]+r[3])return 0x80000000u|buttons[text_id-0x70010000];
        for(uint32_t child=MEM32(widget+0x1C);valid_widget(child);child=MEM32(child+0x18)){
            widget_rect(child,r);
            if(x>=r[0]&&x<r[0]+r[2]&&y>=r[1]&&y<r[1]+r[3])return 0x80000000u|buttons[text_id-0x70010000];
        }
    }
    for(uint32_t child=MEM32(widget+0x1C);valid_widget(child);child=MEM32(child+0x18)) {
        uint32_t hit=widget_hit(child,x,y,depth+1);if(hit)return hit;
    }
    if((flags&0x20)&&MEM32(widget+0x48)!=5){
        float r[4];widget_rect(widget,r);
        if(x>=r[0]&&x<r[0]+r[2]&&y>=r[1]&&y<r[1]+r[3])return widget;
    }
    return 0;
}
uint32_t ma2_gui_dialog_pointer(uint32_t dialog,float x,float y){
    uint32_t form=dialog_form(dialog);
    return form?widget_hit(MEM32(form+0x38),x,y,0):0;
}
uint32_t ma2_gui_hover(uint32_t owner,float x,float y) {
    if(!valid_widget(owner))return 0;
    uint32_t begin=MEM32(owner+4),end=MEM32(owner+8);
    if(end<begin||end-begin>1024)return 0;
    for(uint32_t entry=begin;entry<end;entry+=4){
        uint32_t form=MEM32(entry);if(!valid_widget(form)||(MEM32(form+0x4C)&3)!=3)continue;
        uint32_t hit=widget_hit(MEM32(form+0x38),x,y,0);
        if(hit){
            if(hit&0x80000000u)return hit;
            GuiRegisters r=save_registers();edi=owner;esi=hit;ebx=0;
            PUSH32(esp,0x001CAEA0);RECOMP_ABI_CALL(0x001CAD40,sub_001CAD40);
            restore_registers(&r);return hit;
        }
    }
    return 0;
}

uint32_t ma2_gui_keyboard_dialog(uint32_t *object) {
    uint32_t begin=MEM32(0x5240D0),end=MEM32(0x5240D4);
    if(object)*object=0;
    if(!valid_widget(begin)||end<=begin||end-begin>4096||((begin|end)&3)||
       end>0x03FFF000)return 0;
    uint32_t record=MEM32(end-4);
    if(!valid_widget(record)||MEM32(record+0x10)||MEM32(0x4EC344)!=record)return 0;
    uint32_t owner=MEM32(record+0x1C);
    if(!valid_widget(owner)||MEM32(owner)!=0x48F7D0||!valid_widget(MEM32(owner+0x23C)))return 0;
    if(object)*object=owner;
    return record;
}
static int keyboard_matches(uint32_t record,uint32_t object) {
    uint32_t current;
    return record&&ma2_gui_keyboard_dialog(&current)==record&&current==object;
}
int ma2_gui_keyboard_action(uint32_t record,uint32_t object,uint32_t code,int typed) {
    if(!keyboard_matches(record,object)||MEM8(object+0x250))return 0;
    if(typed) {
        if(code<0x20||(code>=0x7F&&code<0xA0)||code>=0xFFFE||
           (code>=0xD800&&code<=0xDFFF))return 0;
    } else if(code>=0x10000&&
              code!=0x10001&&code!=0x10002&&(code<0x10004||code>0x1000B))return 0;
    if(!code)return 0;
    GuiRegisters r=save_registers();
    uint32_t selected=MEM32(object+0x254);
    uint8_t caps=MEM8(object+0x64),shift=MEM8(object+0x65);
    if(typed) {
        /* WM_CHAR already applies the host's shift/caps state. Ask the retail
         * converter which setting preserves that character, then let the
         * original action enforce length, cursor and name validation. */
        MEM8(object+0x64)=MEM8(object+0x65)=0;
        ecx=object;eax=code;PUSH32(esp,0x0024A4AB);
        RECOMP_ABI_CALL(0x0024A071,sub_0024A071);
        MEM8(object+0x64)=LO16(eax)!=(uint16_t)code;
    }
    MEM32(object+0x254)=code;PUSH32(esp,object);PUSH32(esp,0x0024A2E1);
    RECOMP_ABI_CALL(0x0024A2E6,sub_0024A2E6);
    if(keyboard_matches(record,object)) {
        MEM32(object+0x254)=selected;
        if(typed) {
            int refresh=MEM8(object+0x64)!=caps||MEM8(object+0x65)!=shift;
            MEM8(object+0x64)=caps;MEM8(object+0x65)=shift;
            if(refresh){PUSH32(esp,object);PUSH32(esp,0x0024A425);RECOMP_ABI_CALL(0x0024A0F4,sub_0024A0F4);}
        }
    }
    restore_registers(&r);return 1;
}
uint32_t ma2_gui_keyboard_pointer(uint32_t record,uint32_t object,float x,float y,int activate) {
    if(!keyboard_matches(record,object)||MEM8(object+0x250))return 0;
    /* MAKeyboardDlg keeps its form at +23C; the modal record's +4 is empty. */
    uint32_t form=MEM32(object+0x23C);
    uint32_t hit=widget_hit(MEM32(form+0x38),x,y,0);
    if(hit&0x80000000u)return hit;
    if(!hit)return 0;
    for(unsigned slot=0;slot<55;slot++) {
        uint32_t id=MEM32(object+0x84+slot*4),code=MEM32(object+0x160+slot*4);
        if(!id||!code)continue;
        uint32_t w=ma2_gui_find(form,id);
        /* Focus the logical grid entry even when its text child was hit. */
        if(!valid_widget(w)||!widget_hit(w,x,y,0))continue;
        if(!keyboard_matches(record,object))return 0;
        GuiRegisters r=save_registers();edi=object;esi=w;ebx=0;
        MEMF(object+0x6C)=(float)(slot%11);MEMF(object+0x70)=(float)(slot/11);
        PUSH32(esp,0x0024A6F0);RECOMP_ABI_CALL(0x001CAD40,sub_001CAD40);
        restore_registers(&r);
        if(activate&&!ma2_gui_keyboard_action(record,object,code,0))return 0;
        return w;
    }
    return 0;
}

/* 1.2.2: quick-time-event prompts for every input device (PLAN-1.2.2 items 2 and 3).
 * The game draws the QTE button with its own sprite path; for keyboard/mouse and PlayStation prompts the
 * sprite is swapped for one of the installer's PC sprites (kit/installer/qte_icons.py), which carry the
 * key, mouse button or PlayStation shape in the sprite itself, in that device's colours:
 *   \Interface\PC\QTE\K_<glyph>_<state>.tif  keyboard key      M_<part>_<state>.tif  mouse button / wheel
 *   \Interface\PC\QTE\K_idle.tif              waiting keycap    P_<role>_<state>.tif  PlayStation
 * Nothing is drawn on top (1.2.1 printed the key name over a letterless sprite; on one AMD setup the
 * letters never showed, MA2-EVS34Z). Xbox prompts are the game's own sprites, untouched (this returns 0).
 * Anything unexpected returns 0 as well, so the game draws its own sprite. */
#include <math.h>
#include "platform/pc_frontend.h"
static RECOMP_TLS int qte_busy;
static int qte_range(uint32_t p,unsigned n){return p>=0x10000&&p<0x03FFF000&&n<=0x03FFF000-p;}
/* The button prompt style (controllers lane, pc_prompt_style.h): 0 keyboard/mouse, 1 Xbox, 2 PlayStation.
 * Until that is linked in, the same choice as 1.2.1: keys while keyboard prompts are active, else Xbox.
 * RECOMP_QTE_STYLE=0/1/2 forces one (tests). */
int pc_prompt_style(int player);
int ma2_qte_prompt_style_default(int player){return player>0||pc_input_device()==PC_INPUT_GAMEPAD?1:0;}   /* a guest plays on a pad */
#pragma comment(linker,"/alternatename:pc_prompt_style=ma2_qte_prompt_style_default")
static int qte_popcount4(unsigned m){return (m&1)+(m>>1&1)+(m>>2&1)+(m>>3&1);}
static int qte_style(int player){
    static int forced=-2;
    if(forced==-2){const char *v=getenv("RECOMP_QTE_STYLE");forced=v&&v[0]>='0'&&v[0]<='2'&&!v[1]?v[0]-'0':-1;}
    return forced>=0?forced:pc_prompt_style(player);
}
/* The installer's list of key and mouse sprites (pc_assets/qte-glyphs.txt, "K <id>" / "M <id>"). */
static char qte_glyphs[256][12];static unsigned qte_glyph_count;static int qte_glyphs_loaded;
static int qte_glyph_known(char kind,const char *id){
    if(!qte_glyphs_loaded){
        qte_glyphs_loaded=1;FILE *f=fopen("pc_assets/qte-glyphs.txt","r");char line[64];
        if(f){while(fgets(line,sizeof line,f)&&qte_glyph_count<256){
            char k,name[16];if(line[0]=='#'||sscanf_s(line,"%c %10s",&k,1,name,(unsigned)sizeof name)!=2||(k!='K'&&k!='M'))continue;
            qte_glyphs[qte_glyph_count][0]=k;strcpy_s(qte_glyphs[qte_glyph_count]+1,11,name);qte_glyph_count++;
        }fclose(f);}
    }
    for(unsigned i=0;i<qte_glyph_count;i++)if(qte_glyphs[i][0]==kind&&!strcmp(qte_glyphs[i]+1,id))return 1;
    return 0;
}
extern void *xbox_FramebufferWindowHandle(void);
/* The sprite of a bound key: 'K' + glyph id or 'M' + mouse part. Letters and digits are their own key;
 * punctuation and accented keys show the character the keyboard layout puts on that key (AZERTY etc.). */
static int qte_key_glyph(int key,char *kind,char id[12]){
    static const struct {int key;char kind;const char *id;} named[]={
        {VK_LBUTTON,'M',"L"},{VK_RBUTTON,'M',"R"},{VK_MBUTTON,'M',"M"},{VK_XBUTTON1,'M',"X1"},{VK_XBUTTON2,'M',"X2"},
        {PC_VK_WHEEL_UP,'M',"WU"},{PC_VK_WHEEL_DOWN,'M',"WD"},
        {VK_ESCAPE,'K',"Esc"},{VK_TAB,'K',"Tab"},{VK_CAPITAL,'K',"Caps"},{VK_SHIFT,'K',"Shift"},{VK_LSHIFT,'K',"Shift"},{VK_RSHIFT,'K',"Shift"},
        {VK_CONTROL,'K',"Ctrl"},{VK_LCONTROL,'K',"Ctrl"},{VK_RCONTROL,'K',"Ctrl"},{VK_MENU,'K',"Alt"},{VK_LMENU,'K',"Alt"},{VK_RMENU,'K',"Alt"},
        {VK_SPACE,'K',"Space"},{VK_RETURN,'K',"Enter"},{VK_BACK,'K',"Bksp"},{VK_UP,'K',"Up"},{VK_DOWN,'K',"Down"},{VK_LEFT,'K',"Left"},
        {VK_RIGHT,'K',"Right"},{VK_INSERT,'K',"Ins"},{VK_DELETE,'K',"Del"},{VK_HOME,'K',"Home"},{VK_END,'K',"End"},{VK_PRIOR,'K',"PgUp"},
        {VK_NEXT,'K',"PgDn"},{VK_NUMLOCK,'K',"Num"},{VK_LWIN,'K',"Win"},{VK_RWIN,'K',"Win"},{VK_APPS,'K',"Menu"},{VK_SNAPSHOT,'K',"Prt"},
        {VK_PAUSE,'K',"Pause"},{VK_SCROLL,'K',"ScrLk"},{VK_MULTIPLY,'K',"NumMul"},{VK_ADD,'K',"NumAdd"},{VK_SUBTRACT,'K',"NumSub"},
        {VK_DIVIDE,'K',"NumDiv"},{VK_DECIMAL,'K',"NumDec"}};
    *kind='K';
    for(unsigned i=0;i<sizeof named/sizeof named[0];i++)if(key==named[i].key){*kind=named[i].kind;strcpy_s(id,12,named[i].id);return qte_glyph_known(*kind,id);}
    if(key>=VK_F1&&key<=VK_F24){sprintf_s(id,12,"F%d",key-VK_F1+1);return qte_glyph_known('K',id);}
    if(key>=VK_NUMPAD0&&key<=VK_NUMPAD9){sprintf_s(id,12,"Num%d",key-VK_NUMPAD0);return qte_glyph_known('K',id);}
    unsigned ch=0,lower=0;
    if((key>='A'&&key<='Z')||(key>='0'&&key<='9'))ch=(unsigned)key;
    else if(key>0&&key<256){
        /* The layout the player types with in the game window (this guest thread has no window: its own
         * layout can be the system default rather than the one picked for the game). */
        HWND window=(HWND)xbox_FramebufferWindowHandle();
        HKL layout=GetKeyboardLayout(window?GetWindowThreadProcessId(window,NULL):0);
        ch=lower=MapVirtualKeyExW((UINT)key,MAPVK_VK_TO_CHAR,layout)&0xFFFF;  /* the layout's unshifted character */
        if(ch){wchar_t up[2]={(wchar_t)ch,0};CharUpperW(up);if(up[0])ch=up[0];}   /* keycaps show capitals */
    }
    if(ch){sprintf_s(id,12,"U%04X",ch);if(qte_glyph_known('K',id))return 1;}
    if(lower&&lower!=ch){sprintf_s(id,12,"U%04X",lower);if(qte_glyph_known('K',id))return 1;}   /* e.g. micro sign, not Greek Mu */
    strcpy_s(id,12,"U003F");return qte_glyph_known('K',id);            /* a key with no sprite: "?" */
}
static recomp_func_t qte_method(uint32_t object,unsigned slot){
    if(!qte_range(object,4))return NULL;
    uint32_t vt=MEM32(object);
    if(!qte_range(vt,slot+4))return NULL;
    uint32_t target=MEM32(vt+slot);
    return target>=g_xbox_code_lo&&target<g_xbox_code_hi?recomp_lookup(target):NULL;
}
enum QteReason {
    QTE_OK,QTE_REENTRY,QTE_WIDGET,QTE_CLASS,QTE_STATE,QTE_ROLE,QTE_UV,QTE_ORIGINAL_RELEASE,QTE_DEVICE_LOAD,QTE_STACK,
    QTE_RECT,QTE_SIZE,QTE_GLYPH,QTE_FORM,QTE_ROOT,QTE_TREE_RANGE,QTE_TREE_LIMIT,QTE_TREE_CYCLE,QTE_TREE_OWNER,QTE_TREE_MISSING,
    QTE_PATH,QTE_TEXTURE_RELEASE,QTE_TEXTURE_CLASS,QTE_TEXTURE_SIZE_METHOD,QTE_TEXTURE_SIZE,QTE_REASON_COUNT
};
static const char *const qte_reason_names[]={"replaced","reentry","widget_range","foreign_class","state","role","sub_uv",
    "original_release_method","device_load_method","scratch_stack","rect_bounds","symbol_size","no_sprite","form_range","root_range",
    "tree_range","tree_limit","tree_cycle","tree_owner","tree_missing_qte_or_root","path","texture_release_method","texture_class",
    "texture_size_method","texture_size"};
static uint32_t qte_member(uint32_t object,unsigned offset){
    return qte_range(object,offset+4)?MEM32(object+offset):0;
}
/* One line per session (MA2-EVS34Z: what a QTE did on the player's PC): the first prompt drawn for keyboard,
 * mouse or PlayStation, and the first that fell back to the game's own sprite, if any. RECOMP_QTE_TRACE=1
 * logs the first two of every reason and role, with the widget's details. */
static void qte_log(enum QteReason reason,uint32_t w,int style,const char *sprite,const float *rect){
    static int replaced_logged,fallback_logged,trace=-1;static unsigned traced;static unsigned char seen[QTE_REASON_COUNT][7];
    if(trace<0){const char *value=getenv("RECOMP_QTE_TRACE");trace=value&&value[0]=='1';}
    /* The hook sees every bitmap widget the game draws: only QTE buttons are worth a line. */
    if(reason==QTE_WIDGET||reason==QTE_CLASS||reason==QTE_REENTRY)return;
    unsigned mask=qte_range(w,0xED)?MEM8(w+0xEC):0,role=6;
    switch(mask){case 4:role=0;break;case 1:role=1;break;case 2:role=2;break;case 0x40:role=3;break;case 0x10:role=4;break;case 0x20:role=5;break;}
    int *once=reason==QTE_OK?&replaced_logged:&fallback_logged;
    int detail=trace&&traced<128&&seen[reason][role]<2;
    if(*once&&!detail)return;
    if(detail){seen[reason][role]++;traced++;}
    *once=1;
    static const char *styles[]={"keyboard","xbox","playstation"};
    fprintf(stderr,"[PC-QTE] reason=%s style=%s sprite=%s mask=%02X state=%u textures=%d render=sprite gui_width=%u rect=%.4g,%.4g,%.4g,%.4g",
        qte_reason_names[reason],style>=0&&style<=2?styles[style]:"?",sprite&&sprite[0]?sprite:"-",mask,qte_member(w,0xF0),
        pc_setting_get(PC_TEXTURE_QUALITY,0),pc_display_render_width(640,1),rect?rect[0]:0,rect?rect[1]:0,rect?rect[2]:0,rect?rect[3]:0);
    if(detail)fprintf(stderr," w=%08X authored_id=%u class=%08X form=%08X texture_device=%08X",w,qte_member(w,8),qte_member(w,0),qte_member(w,0x8C),MEM32(0x50C704));
    fprintf(stderr,"\n");
}
static int qte_symbol_size(const float rect[4]){
    /* Original C1CCC10 mode 4 scales x/width by (4:3)/current aspect.
     * Match C1640's existing virtual viewport, preserving authored geometry. */
    unsigned width=pc_display_render_width(640,1);
    return rect[2]*width>=28&&rect[2]*width<=36&&rect[3]*480>=28&&rect[3]*480<=36;
}
static int qte_box(const float r[4]){
    return isfinite(r[0])&&isfinite(r[1])&&isfinite(r[2])&&isfinite(r[3])&&
        r[0]>=0&&r[1]>=0&&r[2]>0&&r[3]>0&&r[0]+r[2]<=1.001f&&r[1]+r[3]<=1.001f;
}
static int qte_runtime_root(uint32_t node){
    /* Actual loaded GuiRootComponent: both original draw and post-draw
     * callbacks are no-ops. Its children still undergo every tree check. */
    return qte_range(node,0x90)&&MEM32(node)==0x47FD90&&MEM32(node+8)==1;
}
/* A trigger prompt moved into mouse order: validate every link/owner of its form independently of
 * unrelated HUD geometry before its position changes. */
static enum QteReason qte_trigger_identity(uint32_t w){
    unsigned id=MEM32(w+8),mask=MEM8(w+0xEC);
    if(!((mask==0x10&&id>=207&&id<=210)||(mask==0x20&&id>=211&&id<=214)))return QTE_ROLE;
    uint32_t form=MEM32(w+0x8C);if(!qte_range(form,0x5C))return QTE_FORM;
    uint32_t root=MEM32(form+0x38);if(!qte_range(root,0x90)||(MEM32(root+8)!=2&&!qte_runtime_root(root)))return QTE_ROOT;
    uint32_t pending[512],seen[512];unsigned count=1,nseen=0;int found=0;pending[0]=root;
    while(count){
        uint32_t node=pending[--count];if(!qte_range(node,0x90))return QTE_TREE_RANGE;
        if(nseen==512)return QTE_TREE_LIMIT;
        for(unsigned i=0;i<nseen;i++)if(seen[i]==node)return QTE_TREE_CYCLE;
        seen[nseen++]=node;found|=node==w;
        if(MEM32(node+0x8C)!=form)return QTE_TREE_OWNER;
        uint32_t next=MEM32(node+0x18),child=MEM32(node+0x1C);
        if(next){if(count==512)return QTE_TREE_LIMIT;pending[count++]=next;}
        if(child){if(count==512)return QTE_TREE_LIMIT;pending[count++]=child;}
    }
    return found?QTE_OK:QTE_TREE_MISSING;
}
static void qte_release(uint32_t resource,unsigned slot){
    recomp_func_t fn=qte_method(resource,slot);
    if(fn){ecx=resource;PUSH32(esp,0x001FE681);RECOMP_ABI_CALL(MEM32(MEM32(resource)+slot),fn);}
}
/* A sprite the game has queued keeps pointing at its texture until the queue is drawn: the game takes no
 * reference of its own. 1.2.1 drew text next, which flushed the queue before the texture was released; a
 * texture released while still queued is used after it was freed (heap corruption, a hang or crash a few
 * frames into the QTE, seen in testing 11-26). So a drawn sprite's texture is released only after two
 * frames have been presented, from a later QTE draw (guest thread). At most 48 wait; the oldest goes first. */
LONG xbox_FramebufferFlipCount(void);
static uint32_t qte_pending[48];static LONG qte_pending_flip[48];static unsigned qte_pending_count;
static void qte_release_due(void){
    LONG now=xbox_FramebufferFlipCount();unsigned kept=0;
    for(unsigned i=0;i<qte_pending_count;i++){
        if(now-qte_pending_flip[i]>=2)qte_release(qte_pending[i],0x30);
        else{qte_pending[kept]=qte_pending[i];qte_pending_flip[kept]=qte_pending_flip[i];kept++;}
    }
    qte_pending_count=kept;
}
static void qte_release_later(uint32_t texture){
    if(qte_pending_count==48){
        qte_release(qte_pending[0],0x30);
        memmove(qte_pending,qte_pending+1,47*sizeof qte_pending[0]);memmove(qte_pending_flip,qte_pending_flip+1,47*sizeof qte_pending_flip[0]);
        qte_pending_count--;
    }
    qte_pending[qte_pending_count]=texture;qte_pending_flip[qte_pending_count]=xbox_FramebufferFlipCount();qte_pending_count++;
}
/* The PC sprite for this prompt: name without folder/extension, "" when the game's own sprite is right (Xbox). */
static enum QteReason qte_sprite(unsigned mask,unsigned state,int style,char name[48]){
    static const char *roles[]={"button_A","button_X","button_Y","button_B","trigger_L","trigger_R"};
    static const char *states[]={"idle","active","pressed","error"};
    unsigned role;enum PcBinding action;int fallback;
    switch(mask){
    case 4:role=0;action=PC_A;fallback=VK_SPACE;break;case 1:role=1;action=PC_X;fallback='R';break;
    case 2:role=2;action=PC_Y;fallback='Q';break;case 0x40:role=3;action=PC_B;fallback='F';break;
    /* Triggers: the mouse binding (fire / alt fire); the key bound to the trigger works too. */
    case 0x10:role=4;action=PC_MOUSE_ALT_FIRE;fallback=VK_RBUTTON;break;case 0x20:role=5;action=PC_MOUSE_FIRE;fallback=VK_LBUTTON;break;
    default:return QTE_ROLE;
    }
    name[0]=0;
    if(style==1)return QTE_OK;
    if(style==2){sprintf_s(name,48,"P_%s_%s",roles[role],states[state]);return QTE_OK;}
    if(state==0){if(!qte_glyph_known('K',"Shift"))return QTE_GLYPH;strcpy_s(name,48,"K_idle");return QTE_OK;}
    char kind,id[12];
    if(!qte_key_glyph(pc_binding_get(action,fallback),&kind,id))return QTE_GLYPH;
    sprintf_s(name,48,"%c_%s_%s",kind,id,states[state]);return QTE_OK;
}
int ma2_gui_qte_draw(uint32_t w){
    enum QteReason reason=QTE_OK;char sprite[48]="";int style=-1;
#define QTE_EARLY(code) do{qte_log(code,w,style,sprite,NULL);return 0;}while(0)
    if(qte_busy)QTE_EARLY(QTE_REENTRY);
    if(!qte_range(w,0xF4))QTE_EARLY(QTE_WIDGET);
    if(MEM32(w)!=0x48A828)QTE_EARLY(QTE_CLASS);
    if(MEM32(w+0xF0)>3)QTE_EARLY(QTE_STATE);
    /* Split screen: each player's HUD (HUD_SS_*_Plyr0/1) carries its own QTE buttons. Two local players
     * split left/right (sub_0016B7DD): player 1 on the left, the guest on the right, so the widget's
     * centre picks whose buttons these are (pc_prompt_style: 0 = player 1, 1 = guest). One player (or
     * 3-4, not offered on PC): player 1, as before. */
    int qte_player=0;unsigned qte_locals=MEM32(0x50C9AC)&0xF;
    if(qte_popcount4(qte_locals)==2&&qte_range(esp-4096,4096)){
        float split[4];widget_rect(w,split);
        if(qte_box(split)&&split[0]+split[2]*0.5f>0.55f)qte_player=1;   /* centre 0.45-0.55: not a half, player 1 */
        static int split_logged[2];
        if(!split_logged[qte_player]){split_logged[qte_player]=1;
            fprintf(stderr,"[PC-QTE] split locals=%X player=%d centre=%.3g style=%d\n",qte_locals,qte_player,split[0]+split[2]*0.5f,qte_style(qte_player));}
    }
    style=qte_style(qte_player);
    if((reason=qte_sprite(MEM8(w+0xEC),MEM32(w+0xF0),style,sprite))!=QTE_OK)QTE_EARLY(reason);
    if(!sprite[0])return 0;                        /* Xbox: the game's own sprite */
    /* Authored QTEs use the complete 32px sprite, never a sub-UV rectangle. */
    if(MEM32(w+0xBC)||MEM32(w+0xC0)||MEM32(w+0xC4)||MEM32(w+0xC8))QTE_EARLY(QTE_UV);
    uint32_t original=MEM32(w+0xB8),device=MEM32(0x50C704);
    recomp_func_t texture_load=qte_method(device,0x60);
    if(!qte_method(original,0x30))QTE_EARLY(QTE_ORIGINAL_RELEASE);
    if(!texture_load)QTE_EARLY(QTE_DEVICE_LOAD);
    if(!qte_range(esp-4096,4096))QTE_EARLY(QTE_STACK);
#undef QTE_EARLY
#define QTE_FINISH(code) do{reason=code;goto finish;}while(0)
    GuiRegisters saved=save_registers();
    qte_busy=1;esp-=1024;uint32_t scratch=esp,texture=0;int success=0;
    qte_release_due();
    float rect[4];widget_rect(w,rect);
    if(!qte_box(rect))QTE_FINISH(QTE_RECT);
    if(!qte_symbol_size(rect))QTE_FINISH(QTE_SIZE);
    /* Keyboard/mouse: the triggers trade places so the left mouse button's prompt is on the left (as in 1.2.1).
     * No guest geometry/input is changed. */
    unsigned trigger_id=MEM32(w+8),trigger_mask=MEM8(w+0xEC);
    if(style==0&&((trigger_mask==0x10&&trigger_id>=207&&trigger_id<=210)||(trigger_mask==0x20&&trigger_id>=211&&trigger_id<=214))){
        if((reason=qte_trigger_identity(w))!=QTE_OK)goto finish;
        int delta=trigger_mask==0x10?(trigger_id<209?76:80):-(trigger_id<213?76:80);
        rect[0]+=delta*(rect[2]/32.0f);
        if(!qte_box(rect))QTE_FINISH(QTE_RECT);
    }
    char *path=(char *)(g_xbox_mem_offset+scratch+256);
    int length=snprintf(path,128,"\\Interface\\PC\\QTE\\%s.tif",sprite);
    if(length<=0||length>=128)QTE_FINISH(QTE_PATH);
    MEM32(scratch+224)=scratch+256;MEM32(scratch+228)=scratch+256+length;MEM32(scratch+232)=scratch+384;
    ecx=device;PUSH32(esp,0);PUSH32(esp,0);PUSH32(esp,scratch+224);
    PUSH32(esp,0x001FE5FF);RECOMP_ABI_CALL(MEM32(MEM32(device)+0x60),texture_load);texture=eax;
    if(!qte_method(texture,0x30))QTE_FINISH(QTE_TEXTURE_RELEASE);
    if(MEM32(texture)!=MEM32(original))QTE_FINISH(QTE_TEXTURE_CLASS);
    recomp_func_t dimensions=qte_method(texture,8);
    if(!dimensions)QTE_FINISH(QTE_TEXTURE_SIZE_METHOD);
    ecx=texture;PUSH32(esp,scratch+212);PUSH32(esp,scratch+208);
    PUSH32(esp,0x001FE6C5);RECOMP_ABI_CALL(MEM32(MEM32(texture)+8),dimensions);
    if(MEM32(scratch+208)!=32||MEM32(scratch+212)!=32)QTE_FINISH(QTE_TEXTURE_SIZE);
    memcpy((void *)(g_xbox_mem_offset+scratch),rect,16);
    float uv[4]={0,0,1,1};unsigned flags=MEM32(w+0xD8);
    if(flags&0x10)uv[3]=-1;if(flags&0x20)uv[2]=-1;
    memcpy((void *)(g_xbox_mem_offset+scratch+16),uv,16);
    /* The widget's own tint and opacity, as the game draws its sprite (fades and flashes stay the game's). */
    uint32_t color=(MEM32(w+0xCC)&0xFFFFFF)|((uint32_t)MEM8(w+0xD4)<<24);
    PUSH32(esp,0x001FE810);RECOMP_ABI_CALL(0x00018DE0,sub_00018DE0);uint32_t context=eax;
    PUSH32(esp,MEM32(w+0xD0));PUSH32(esp,color);PUSH32(esp,scratch);PUSH32(esp,context);
    eax=texture;edi=scratch+16;PUSH32(esp,0x001FE81F);RECOMP_ABI_CALL(0x0007E4E0,sub_0007E4E0);
    success=1;
finish:
    qte_log(reason,w,style,sprite,rect);
#undef QTE_FINISH
    if(texture){if(success)qte_release_later(texture);else qte_release(texture,0x30);}   /* not queued: at once */
    restore_registers(&saved);qte_busy=0;return success;
}
