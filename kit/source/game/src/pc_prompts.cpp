#include "pc_settings.h"
#include "pc_lang.h"
#include "platform/pc_frontend.h"
#include "ma2_startup_policy.h"
#include "pc_prompt_style.h"
#include "pc_prompts_lang.h"
#include <windows.h>
#include <cstdio>
#include <vector>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <cwctype>
extern "C" ptrdiff_t g_xbox_mem_offset;
extern "C" uint32_t xbox_HeapAlloc(uint32_t,uint32_t);

static const int defaults[PC_BINDING_COUNT]={VK_RETURN,VK_BACK,VK_SPACE,'F','R','Q','1','2','C','V','A','D','S','W',VK_SHIFT,VK_CONTROL,VK_LBUTTON,VK_RBUTTON};
extern "C" uint32_t ma2_pc_wide(const wchar_t *text)
{
    static std::mutex lock;
    static std::unordered_map<std::wstring,uint32_t> strings;
    std::lock_guard<std::mutex> guard(lock);
    auto it=strings.find(text);if(it!=strings.end())return it->second;
    size_t bytes=(wcslen(text)+1)*sizeof(wchar_t);
    uint32_t address=xbox_HeapAlloc((uint32_t)bytes,16);
    if(!address)return 0;
    memcpy((void *)(g_xbox_mem_offset+address),text,bytes);
    strings.emplace(text,address);return address;
}
/* Our own finished text, kept by its words (the game may draw a copy of the string, not our pointer). */
static std::mutex final_lock;
static std::unordered_set<std::wstring> final_strings;
extern "C" uint32_t ma2_pc_wide_final(const wchar_t *text)
{
    uint32_t address=ma2_pc_wide(text);
    if(address){std::lock_guard<std::mutex> guard(final_lock);final_strings.insert(text);}
    return address;
}
static bool is_final(const std::wstring &text)
{
    std::lock_guard<std::mutex> guard(final_lock);
    return final_strings.count(text)!=0;
}
static std::wstring key_name(PcBinding action)
{
    wchar_t name[64];ma2_key_display_name(pc_binding_get(action,defaults[action]),name,64);   // pc_lang.cpp (wheel included)
    return name;
}
static bool word_char(wchar_t c)
{
    WORD type=0;
    return c==L'_' || (GetStringTypeW(CT_CTYPE1,&c,1,&type) && (type&(C1_ALPHA|C1_DIGIT)));
}
static std::wstring button_label(PcBinding action,std::wstring following)
{
    /* A tutorial viewed from Pause still describes its gameplay binding.
     * Only explicit menu commands use the fixed menu confirm/cancel keys. */
    for(auto &c:following)c=(wchar_t)towlower(c);
    size_t first=following.find_first_not_of(L" \t\r\n");
    if(first!=std::wstring::npos)following.erase(0,first);
    if(action==PC_START && (pc_input_context()==PC_INPUT_GAMEPLAY ||
        following.compare(0,31,L"to review the current objective")==0 ||
        following.compare(0,25,L"to view mission objective")==0))return L"Esc";
    if(pc_input_context()==PC_INPUT_MENU && (action==PC_A || action==PC_B)) {
        static const wchar_t *commands[]={L"to continue",L"to confirm",L"to select mission",L"to join",
            L"to update",L"to try again",L"to read this message",L"to start the troubleshooter",L"to cancel"};
        for(const wchar_t *command:commands) {
            size_t n=wcslen(command);
            if(following.compare(0,n,command)==0 && (n==following.size() || !word_char(following[n])))
                return action==PC_A?L"Enter":L"Esc";
        }
    }
    return key_name(action);
}
static void replace(std::wstring &text,const wchar_t *phrase,const std::wstring &replacement,bool bounded=false,
                    bool preserve_case=false,PcBinding context_button=PC_BINDING_COUNT)
{
    std::wstring lower=text,needle=phrase;
    for(auto &c:lower)c=(wchar_t)towlower(c);
    for(auto &c:needle)c=(wchar_t)towlower(c);
    size_t from=0;
    while((from=lower.find(needle,from))!=std::wstring::npos) {
        if(bounded && ((from && word_char(lower[from-1])) ||
            (from+needle.size()<lower.size() && word_char(lower[from+needle.size()])))) {
            from+=needle.size();continue;
        }
        std::wstring value=context_button==PC_BINDING_COUNT?replacement:button_label(context_button,lower.substr(from+needle.size()));
        if(context_button==PC_START && needle==L"press start")value=L"Press "+value;
        if(preserve_case && !value.empty() && iswlower(text[from]))value[0]=(wchar_t)towlower(value[0]);
        text.replace(from,needle.size(),value);
        for(auto &c:value)c=(wchar_t)towlower(c);
        lower.replace(from,needle.size(),value);from+=value.size();
    }
}
/* 1.2.2: PlayStation names, by position (Cross = A, Circle = B, Square = X, Triangle = Y). */
static const wchar_t *ps_name(PcBinding action)
{
    switch(action){case PC_A:return ma2_text(MA2_T_PS_CROSS);case PC_B:return ma2_text(MA2_T_PS_CIRCLE);
    case PC_X:return ma2_text(MA2_T_PS_SQUARE);case PC_Y:return ma2_text(MA2_T_PS_TRIANGLE);
    case PC_WHITE:return ma2_text(MA2_T_PS_R1);case PC_BLACK:return ma2_text(MA2_T_PS_L1);
    case PC_MOUSE_FIRE:case PC_RIGHT_TRIGGER:return ma2_text(MA2_T_PS_R2);
    case PC_MOUSE_ALT_FIRE:case PC_LEFT_TRIGGER:return ma2_text(MA2_T_PS_L2);case PC_START:return ma2_text(MA2_T_PS_OPTIONS);default:return L"";}
}
/* "Press A to continue": the key the player binds (keyboard), or with ps the PlayStation button's name. */
static void replace_bare_buttons(std::wstring &text,bool ps=false)
{
    std::wstring lower=text;
    for(auto &c:lower)c=(wchar_t)towlower(c);
    size_t from=0;
    while((from=lower.find(L"press",from))!=std::wstring::npos) {
        size_t start=from;from+=5;
        if((start && word_char(lower[start-1])) || from==lower.size() || !iswspace(lower[from]))continue;
        size_t button=from;
        while(button<lower.size() && iswspace(lower[button]))button++;
        /* Consume the complete authored whitespace-separated code, not just
         * its first letter, retaining the existing standalone-token boundary. */
        while(button<lower.size()) {
            if(button+1<lower.size() && word_char(lower[button+1]))break;
            PcBinding action=PC_BINDING_COUNT;
            if(!iswupper(text[button]))break; /* W-05: real button letters are upper case ("press a key" is not A) */
            switch(lower[button]) {
                case L'a':action=PC_A;break;case L'b':action=PC_B;break;
                case L'x':action=PC_X;break;case L'y':action=PC_Y;break;
                default:break;
            }
            if(action==PC_BINDING_COUNT)break;
            size_t next=button+1;
            while(next<lower.size() && iswspace(lower[next]))next++;
            // Full button prose is handled by the existing tokens below.
            if(next>button+1 && lower.compare(next,6,L"button")==0 &&
                (next+6==lower.size() || !word_char(lower[next+6])))break;
            std::wstring label=ps?std::wstring(ps_name(action)):button_label(action,lower.substr(next));
            text.replace(button,1,label);lower.replace(button,1,label);
            from=button+label.size();
            button=from;
            while(button<lower.size() && iswspace(lower[button]))button++;
            if(button==from)break;
            /* An authored dialog can omit the second Press: "Press A to
             * update or B to cancel". Stay within this instruction clause,
             * and accept only the explicit standalone cancel alternative. */
            size_t cancel=lower.find(L" or b to cancel",button);
            size_t end=lower.find_first_of(L".!?;\r\n",button);
            if(cancel!=std::wstring::npos && (end==std::wstring::npos || cancel<end) &&
                (cancel+15==lower.size() || !word_char(lower[cancel+15]))) {
                std::wstring value=ps?std::wstring(ps_name(PC_B)):button_label(PC_B,lower.substr(cancel+6));
                text.replace(cancel+4,1,value);lower.replace(cancel+4,1,value);
            }
        }
    }
}
/* 1.2.2: the other five languages. Their prompt words are learnt once from the player's text.mgf (each text lined
 * up with its English twin, pc_prompts_lang.cpp); nothing learnt = the game's own words, as in 1.2.1. */
extern "C" BOOL xbox_translate_path(const char *xbox_path, WCHAR *host_path_buf, DWORD buf_size);
static const ma2prompt::Lang *local_prompts()
{
    static std::once_flag once;
    static ma2prompt::Table english, local;
    static ma2prompt::Lang lang;
    static bool ready = false;
    std::call_once(once, [] {
        WCHAR host[MAX_PATH];
        if (!xbox_translate_path("D:\\text.mgf", host, MAX_PATH)) return;
        HANDLE h = CreateFileW(host, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        std::vector<uint8_t> bytes;
        LARGE_INTEGER size{};
        if (GetFileSizeEx(h, &size) && size.QuadPart > 64 && size.QuadPart < (64 << 20)) {
            bytes.resize((size_t)size.QuadPart);
            DWORD got = 0;
            if (!ReadFile(h, bytes.data(), (DWORD)bytes.size(), &got, nullptr) || got != bytes.size()) bytes.clear();
        }
        CloseHandle(h);
        std::string folder = ma2_lang_ini_name(ma2_lang());
        for (auto &c : folder) c = (char)tolower((unsigned char)c);
        if (bytes.empty() || !ma2prompt::read_text_tables(bytes, "english", english) ||
            !ma2prompt::read_text_tables(bytes, folder.c_str(), local)) {
            fprintf(stderr, "[LANG] prompts: text.mgf not readable; the game's own words\n");
            return;
        }
        lang.learn(local, english, ma2_lang() == MA2_PC_LANG_JA);
        ready = lang.learnt();
        fprintf(stderr, "[LANG] prompts: %s\n", ready ? lang.summary().c_str() : "nothing learnt; the game's own words");
    });
    return ready ? &lang : nullptr;
}
static std::wstring local_label(ma2prompt::Control c, const std::wstring &english_following, bool pad, bool ps)
{
    using namespace ma2prompt;
    if (ps) switch (c) {   /* 1.2.2: Button prompts = PlayStation (pad lane), Sony's names in this language */
        case A: return ps_name(PC_A); case B: return ps_name(PC_B); case X: return ps_name(PC_X); case Y: return ps_name(PC_Y);
        case WHITE: return ps_name(PC_WHITE); case BLACK: return ps_name(PC_BLACK);
        case RT: return ps_name(PC_RIGHT_TRIGGER); case LT: return ps_name(PC_LEFT_TRIGGER);
        case START: return ps_name(PC_START); default: return std::wstring();   /* sticks, D-pad: the game's words */
    }
    if (pad) switch (c) {
        case WHITE: return L"RB"; case BLACK: return L"LB"; case RT: return L"RT"; case LT: return L"LT";
        case START: return L"Menu"; default: return std::wstring();   /* A B X Y, sticks, D-pad: the game's words */
    }
    switch (c) {
        case A: return button_label(PC_A, english_following);
        case B: return button_label(PC_B, english_following);
        case X: return button_label(PC_X, english_following);
        case Y: return button_label(PC_Y, english_following);
        case START: return button_label(PC_START, english_following);
        case WHITE: return key_name(PC_WHITE);
        case BLACK: return key_name(PC_BLACK);
        case RT: return key_name(PC_MOUSE_FIRE);
        case LT: return key_name(PC_MOUSE_ALT_FIRE);
        case LCLICK: return key_name(PC_LEFT_THUMB);
        case RCLICK: return key_name(PC_RIGHT_THUMB);
        case LSTICK: return key_name(PC_MOVE_FORWARD) + L" / " + key_name(PC_MOVE_LEFT) + L" / " + key_name(PC_MOVE_BACK) + L" / " + key_name(PC_MOVE_RIGHT);
        case RSTICK: return ma2_text(MA2_T_PROMPT_MOUSE);
        case DPAD: return ma2_text(MA2_T_PROMPT_ARROWS);
        default: return std::wstring();
    }
}
/* RECOMP_LANG_TRACE=1: each rewritten prompt, once per input change, as UTF-8 (tests read the log). */
static void trace_prompt(const std::wstring &was,const std::wstring &now)
{
    static int trace=-1;
    if(trace<0){const char *e=getenv("RECOMP_LANG_TRACE");trace=e && *e && *e!='0';}
    if(!trace)return;
    auto utf8=[](const std::wstring &w){
        std::string s(w.size()*3+1,'\0');
        int n=WideCharToMultiByte(CP_UTF8,0,w.c_str(),(int)w.size(),&s[0],(int)s.size(),nullptr,nullptr);
        s.resize(n>0?(size_t)n:0);
        for(auto &c:s)if(c=='\r'||c=='\n')c=' ';
        return s;
    };
    fprintf(stderr,"[LANG] prompt: %s => %s\n",utf8(was).c_str(),utf8(now).c_str());
}
extern "C" uint32_t ma2_pc_prompt_text(uint32_t original)
{
    if(original<0x10000 || original>=0x04000000)return original;
    const wchar_t *p=(const wchar_t *)(g_xbox_mem_offset+original);
    size_t limit=(0x04000000-original)/sizeof(wchar_t);
    if(limit>2048)limit=2048;
    size_t length=wcsnlen(p,limit);if(length==limit)return original;
    std::wstring text(p,length),before=text;
    struct PromptCache {
        unsigned revision;
        HKL layout;
        int style;
        std::unordered_map<std::wstring,uint32_t> results;
    };
    static thread_local PromptCache cache={};
    unsigned revision=pc_input_revision();
    HKL layout=GetKeyboardLayout(0);
    int style=pc_prompt_style(0);   /* 1.2.2: keyboard, Xbox or PlayStation names */
    if(cache.revision!=revision || cache.layout!=layout || cache.style!=style) {
        cache.results.clear();cache.revision=revision;cache.layout=layout;cache.style=style;
    }
    auto previous=cache.results.find(text);
    if(previous!=cache.results.end())return previous->second?previous->second:original;
    bool pad=style!=PC_PROMPTS_KEYBOARD,ps=style==PC_PROMPTS_PLAYSTATION;
    if(ma2_lang()!=MA2_PC_LANG_EN) {
        const ma2prompt::Lang *L=local_prompts();
        uint32_t result=0;
        if(L && !is_final(text) && !L->keep_as_is(text) &&
           L->rewrite(text,[pad,ps](ma2prompt::Control c,const std::wstring &f){return local_label(c,f,pad,ps);},!pad,nullptr))
            result=ma2_pc_wide(text.c_str());
        if(result)trace_prompt(before,text);
        if(cache.results.size()>=128)cache.results.clear();
        cache.results.emplace(std::move(before),result);
        return result?result:original;
    }
    /* Add Guest (split screen): the new player joins on a controller, never on the keyboard, so the
     * dialog keeps the game's own text, "Press START on the new player's controller." (owner 11-23:
     * START, not a pad brand's name for it). Every other prompt is rewritten as before. */
    if(text.find(L"new player's controller")!=std::wstring::npos){
        if(cache.results.size()>=128)cache.results.clear();
        cache.results.emplace(std::move(before),0);
        return original;
    }
    if(!pad) {
        replace_bare_buttons(text);
        /* Pull describes a trigger action, not arbitrary lore prose. */
        replace(text,L"Pull the Right trigger",L"Press "+key_name(PC_MOUSE_FIRE),true,true);
        replace(text,L"Pull Right trigger",L"Press "+key_name(PC_MOUSE_FIRE),true,true);
        replace(text,L"Pull the Left trigger",L"Press "+key_name(PC_MOUSE_ALT_FIRE),true,true);
        replace(text,L"Pull Left trigger",L"Press "+key_name(PC_MOUSE_ALT_FIRE),true,true);
    }
    if(ps)replace_bare_buttons(text,true);
    struct Token {const wchar_t *text;PcBinding action;const wchar_t *pad;};
    static const Token tokens[]={
        {L"the White button",PC_WHITE,L"RB"},{L"White button",PC_WHITE,L"RB"},
        {L"the Black button",PC_BLACK,L"LB"},{L"Black button",PC_BLACK,L"LB"},
        {L"the Right trigger",PC_MOUSE_FIRE,L"RT"},{L"Right trigger",PC_MOUSE_FIRE,L"RT"},
        {L"the Left trigger",PC_MOUSE_ALT_FIRE,L"LT"},{L"Left trigger",PC_MOUSE_ALT_FIRE,L"LT"},
        {L"the A button",PC_A,L"A"},{L"A button",PC_A,L"A"},
        {L"the B button",PC_B,L"B"},{L"B button",PC_B,L"B"},
        {L"the X button",PC_X,L"X"},{L"X button",PC_X,L"X"},
        {L"the Y button",PC_Y,L"Y"},{L"Y button",PC_Y,L"Y"},
        {L"the START button",PC_START,L"Menu"},{L"START button",PC_START,L"Menu"},
        {L"Press START",PC_START,L"Menu"}};
    for(const auto &t:tokens) {
        std::wstring label=ps?ps_name(t.action):pad?t.pad:key_name(t.action);
        if(!wcscmp(t.text,L"Press START"))label=L"Press "+label;
        replace(text,t.text,label,true,!wcscmp(t.text,L"Press START"),
            !pad && (t.action==PC_A || t.action==PC_B || t.action==PC_START)?t.action:PC_BINDING_COUNT);
    }
    if(!pad) {
        /* Stick clicks are buttons; resolve them before generic stick movement. */
        const std::wstring left_click=L"Press "+key_name(PC_LEFT_THUMB);
        const std::wstring right_click=L"Press "+key_name(PC_RIGHT_THUMB);
        replace(text,L"Click the Left thumbstick",left_click,true,true);
        replace(text,L"Click Left thumbstick",left_click,true,true);
        replace(text,L"Click the Right thumbstick",right_click,true,true);
        replace(text,L"Click Right thumbstick",right_click,true,true);
        replace(text,L"Press the Left thumbstick",left_click,true,true);
        replace(text,L"Press Left thumbstick",left_click,true,true);
        replace(text,L"Press the Right thumbstick",right_click,true,true);
        replace(text,L"Press Right thumbstick",right_click,true,true);
        static const struct {const wchar_t *word;PcBinding action;} directions[]={
            {L"up",PC_MOVE_FORWARD},{L"down",PC_MOVE_BACK},{L"left",PC_MOVE_LEFT},{L"right",PC_MOVE_RIGHT}};
        for(const auto &direction:directions) {
            std::wstring label=L"Press "+key_name(direction.action);
            replace(text,(std::wstring(L"Move the Left thumbstick ")+direction.word).c_str(),label,true,true);
            replace(text,(std::wstring(L"Move Left thumbstick ")+direction.word).c_str(),label,true,true);
        }
        replace(text,L"D-pad",L"arrow keys",true);
        replace(text,L"left thumbstick",key_name(PC_MOVE_FORWARD)+L" / "+key_name(PC_MOVE_LEFT)+L" / "+key_name(PC_MOVE_BACK)+L" / "+key_name(PC_MOVE_RIGHT));
        replace(text,L"right thumbstick",L"mouse");
    }
    uint32_t result=before==text?0:ma2_pc_wide(text.c_str());
    if(result)trace_prompt(before,text);
    /* Match by text rather than guest address: temporary strings and level
     * reloads reuse addresses. A zero entry means return this caller's own
     * unchanged pointer. Input revisions keep live tutorials responsive. */
    if(cache.results.size()>=128)cache.results.clear();
    cache.results.emplace(std::move(before),result);
    return result?result:original;
}
extern "C" uint32_t ma2_scn_text(uint32_t id,uint32_t original); /* scenario/ma2_scenario.c */
extern "C" int ma2_scn_editor_test_level(void);                  /* scenario/ma2_scenario.c */
extern "C" uint32_t ma2_pc_localized(uint32_t id,uint32_t original)
{
    if(id>=0x00F00000 && id<0x01000000)return ma2_scn_text(id,original);
    if(id>=0x70020000 && id<0x70030000)return ma2_bots_localized(id,original);
    if(id>=0x70000000 && id<0x70001000)return ma2_pc_page_text(id);
    int style=pc_prompt_style(0);
    bool pad=style!=PC_PROMPTS_KEYBOARD;
    if(id==94)return ma2_pc_wide(ma2_text(style==PC_PROMPTS_PLAYSTATION?MA2_T_PRESS_START_PS:pad?MA2_T_PRESS_START_PAD:MA2_T_PRESS_START_KEYS));
    if(id>=0x70010000&&id<0x70010006) {
        static const wchar_t *pad_names[]={L"A",L"B",L"X",L"Y",L"RB",L"LB"};
        static const PcBinding binding[]={PC_A,PC_B,PC_X,PC_Y,PC_WHITE,PC_BLACK};
        unsigned n=id-0x70010000;
        if(style==PC_PROMPTS_PLAYSTATION)return ma2_pc_wide(ps_name(binding[n]));   /* 1.2.2: Cross, Circle, ... in this language */
        if(pad)return ma2_pc_wide(pad_names[n]);
        std::wstring label=n==0?ma2_text(MA2_T_FOOTER_ENTER):n==1?ma2_text(MA2_T_FOOTER_ESC):key_name(binding[n]);
        int key=pc_binding_get(binding[n],defaults[binding[n]]);
        Ma2PcText short_name=MA2_T_COUNT;
        if(n>1)switch(key){
            case VK_LBUTTON:short_name=MA2_T_SHORT_LMB;break;case VK_RBUTTON:short_name=MA2_T_SHORT_RMB;break;
            case VK_MBUTTON:short_name=MA2_T_SHORT_MMB;break;case VK_XBUTTON1:short_name=MA2_T_SHORT_M4;break;case VK_XBUTTON2:short_name=MA2_T_SHORT_M5;break;
            case VK_BACK:short_name=MA2_T_SHORT_BKSP;break;case VK_CAPITAL:short_name=MA2_T_SHORT_CAPS;break;
            case VK_PRIOR:short_name=MA2_T_SHORT_PGUP;break;case VK_NEXT:short_name=MA2_T_SHORT_PGDN;break;
            case VK_INSERT:short_name=MA2_T_SHORT_INS;break;case VK_DELETE:short_name=MA2_T_SHORT_DEL;break;
            case VK_SCROLL:short_name=MA2_T_SHORT_SCRLK;break;case VK_SNAPSHOT:short_name=MA2_T_SHORT_PRTSC;break;
        }
        if(short_name!=MA2_T_COUNT)label=ma2_text(short_name);
        /* W-17: the footer draws the key right before its caption ("1 Player Options"); brackets set it
         * apart. The glyph slot is narrow: "[Enter]" ran into the caption before it ("Back[Enter]", seen live),
         * so only names of up to 4 characters get brackets. */
        // 1.2.2: in the other languages the game's own captions are longer (German "Back" and "Cancel"), so the fixed
        // Enter / Esc legends drop the brackets to keep clear of the next legend; English keeps 1.2.1's look.
        if(label.size()<=4&&(n>1||ma2_lang()==MA2_PC_LANG_EN))label=L"["+label+L"]";
        return ma2_pc_wide(label.c_str());
    }
    // W-04: the one working Multiplayer entry is the offline bot match. Only the game's own text for these ids is
    // replaced (in English the 1.2.1 check; in the other languages the disc's text for the same id, 1.2.2).
    if((id==0x7CEB||id==0x92D)&&original){
        const wchar_t *was=(const wchar_t*)(g_xbox_mem_offset+original),*own=ma2_lang()==MA2_PC_LANG_EN?nullptr:ma2_game_text(id);
        if(id==0x7CEB&&(own?!wcscmp(was,own):!wcscmp(was,L"LOCAL XBOX CONSOLE")))return ma2_pc_wide(ma2_text(MA2_T_BOT_MATCH));
        if(id==0x92D&&(own?!wcscmp(was,own):!wcsncmp(was,L"Go head-to-head",15)))return ma2_pc_wide(ma2_text(MA2_T_BOT_MATCH_DESC));
    }
    // Playtest 11-17: in a mission or match started by the Scenario Editor's Test, the pause menu's "Quit to Main Hub"
    // (text 0xE) goes back to the editor, so it says so. Retail and Custom Scenarios played from the menu keep the game's text.
    if(id==0xE&&ma2_scn_editor_test_level())return ma2_pc_wide(ma2_text(MA2_T_RETURN_EDITOR));
    // Keep the stored/localized message intact. Resolve its prompts when it
    // is measured/drawn so an already-visible tutorial can change devices.
    return original;
}
