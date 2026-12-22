/* 1.2.2: keyboard prompts in the game's other five languages (French, German, Italian, Japanese, Spanish).
 *
 * The English prompts are rewritten by fixed English phrases in pc_prompts.cpp ("Press A to ...",
 * "Pull the Right trigger", ...), unchanged since 1.2.1. The other languages say the same things in their own
 * words ("Appuyez sur A pour ...", "Drucken Sie A, um ...", "A botan o oshite ..."). Those words are not written
 * here: they are learnt when the game starts from the game's own text tables (the player's text.mgf), by lining
 * each prompt up with its English twin (the same text id):
 *
 *  - the press phrase and the word after the button ("appuyez sur" ... "pour", "drucken sie" ... "um",
 *    "premi" ... "per", "presiona" ... "para", "botan"), from the prompts whose English is "Press A to ...";
 *  - the word for a button ("touche", "Taste", "pulsante", "boton"), from the button prompts without a letter;
 *  - the names of the triggers, thumbsticks, D-pad and the White and Black buttons: the words that the prompts
 *    naming the same control in English have in common ("gachette droite", "rechten Schalter", "migi toriga"),
 *    the short words seen before them ("la", "den"), and the words that mark a thumbstick click.
 *
 * A capital A, B, X or Y (or START) counts as a button only next to one of those words, so the Italian and
 * Spanish word "A", the German "E/A" (I/O) and the X and Y axis labels stay as they are. A prompt whose English
 * twin names no button keeps its letters. Anything not learnt (a phrase seen fewer than twice, a control whose
 * prompts disagree) is not rewritten: the game's own words then show, as in 1.2.1.
 *
 * No Windows calls, so tests/game/prompts_lang_test.cpp runs the same code over a text.mgf.
 */
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ma2prompt {

enum Control { A, B, X, Y, START, WHITE, BLACK, RT, LT, LSTICK, RSTICK, LCLICK, RCLICK, DPAD, CONTROL_COUNT };
const char *control_name(Control c);

typedef std::unordered_map<uint32_t, std::wstring> Table;

/* One language's Persistent and Mission tables (interface/text/<language>/*.mgtext) from the bytes of text.mgf;
 * language is the folder name ("english", "german", ...). False when the archive is not readable. */
bool read_text_tables(const std::vector<uint8_t> &mgf, const char *language, Table &out);

/* The label for one control. english_following is the English twin's text after this button ("to continue",
 * "to cancel"), when the prompt lined up with it; empty otherwise. An empty result keeps the game's words. */
typedef std::function<std::wstring(Control, const std::wstring &english_following)> Labeler;

class Lang {
public:
    /* local: the running language's tables; english: the English ones (kept by pointer: keep it alive).
     * japanese: words are not separated by spaces. */
    void learn(const Table &local, const Table &english, bool japanese);
    bool learnt() const { return !press.empty() || !after.empty(); }
    /* The Add Guest dialog (English "Press START on the new player's controller."), which keeps the game's words. */
    bool keep_as_is(const std::wstring &text) const;
    /* Rewrites the controls in text; true when something changed. found (optional) lists each control met. */
    bool rewrite(std::wstring &text, const Labeler &label, std::vector<Control> *found = nullptr) const;
    /* With press_verbs (keyboard prompts), "pull" before a trigger and "click" before a thumbstick become the
     * language's press phrase, as English "Pull the Right trigger" becomes "Press <key>". */
    bool rewrite(std::wstring &text, const Labeler &label, bool press_verbs, std::vector<Control> *found) const;
    std::string summary() const;   /* what was learnt, as UTF-8, for the log */

private:
    struct Term { std::wstring words; Control control; };
    bool japanese_ = false;
    std::vector<std::vector<std::wstring>> press;   /* lower-case words, e.g. {"appuyez","sur"} */
    std::unordered_set<std::wstring> after;         /* lower-case word right after the button: "pour", "um", "botan" */
    std::unordered_set<std::wstring> button_word;   /* lower case: "touche", "taste", "botan" */
    std::vector<Term> terms;                        /* longest first */
    std::unordered_set<std::wstring> articles;      /* lower-case short words seen right before a term */
    std::unordered_set<std::wstring> click_words;   /* a thumbstick term next to one of these is a click */
    std::vector<std::wstring> press_main;           /* the commonest press phrase ("drucken sie") */
    std::wstring press_text;                        /* the same as the game writes it ("Drucken Sie") */
    std::vector<std::vector<std::wstring>> verbs;   /* "ziehen sie" (pull), "klicken sie", "haz clic con" (click) */
    std::wstring ja_press;                          /* Japanese: the verb after a button ("o o(su) (press)") */
    std::vector<std::wstring> ja_verbs;             /* Japanese: "o hi(ku) (pull)" (pull), "o kurikku (click)" (click) */
    std::unordered_map<std::wstring, uint32_t> ids; /* local text -> id, for the English twin */
    const Table *english_ = nullptr;
    std::unordered_set<uint32_t> keep_ids;          /* Add Guest */
};

}  // namespace ma2prompt
