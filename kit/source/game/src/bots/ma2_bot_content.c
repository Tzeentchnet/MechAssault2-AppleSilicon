/* MechAssault 2 offline bots - content module (localized menu strings and
 * pilot callsigns). Implements only the "Content" section of
 * bots/shared/ma2_bot_api.h.
 *
 * Source is pure ASCII: every non-ASCII character is a \uXXXX escape so the
 * file compiles identically with or without /utf-8.
 */
#include "ma2_bot_api.h"

/* Index order must match enum Ma2BotText: BOTS, RED_BOTS, BLUE_BOTS,
 * BOT_SKILL, OFF, SKILL_RECRUIT, SKILL_REGULAR, SKILL_VETERAN, SKILL_ELITE, SKILL_MIXED,
 * DESC_RECRUIT, DESC_REGULAR, DESC_VETERAN, DESC_ELITE, DESC_MIXED.
 * Row order must match enum Ma2Language: EN, FR, DE, IT, JA, ES. */
static const wchar_t *const ma2_bot_text_table[MA2_LANG_COUNT][MA2_TEXT_COUNT] = {
    /* English */
    {
        L"Bots:", L"Red Bots:", L"Blue Bots:", L"Bot Skill:", L"Off",
        L"Recruit", L"Regular", L"Veteran", L"Elite", L"Mixed",
        L"Fresh from the academy. Slow on the trigger and easily rattled.", L"Line pilots who know their machines but rarely surprise you.", L"Hardened pilots. They flank, take cover and punish mistakes.", L"The deadliest aces in the Inner Sphere. Expect no mercy.", L"A real lobby: green rookies, hardened aces and the odd Dragoon legend side by side.",
        L"Dragoon", L"Legendary mercenary MechWarriors. They read your every move, strike as one and never let up.",
        L"Bots on this team. A team holds 6 players, you included; you join the side the counts leave short.",
        L"How many bots you fight (up to 11). Choose Off to explore the map on your own.",
        L"Grinder is two-player co-op: one bot partner at most."
    },
    /* French */
    {
        L"Bots :", L"Bots Rouges :", L"Bots Bleus :", L"Niveau des Bots :", L"Non",
        L"Recrue", L"Standard", L"V\u00E9t\u00E9ran", L"\u00C9lite", L"Mixte",
        L"Tout juste sortis de l'acad\u00E9mie. Lents \u00E0 tirer et vite d\u00E9stabilis\u00E9s.", L"Des pilotes de ligne qui connaissent leur machine, sans plus.", L"Des pilotes aguerris. Ils contournent, se couvrent et punissent les erreurs.", L"Les as les plus redoutables de la Sph\u00E8re int\u00E9rieure. Aucune piti\u00E9.", L"Un vrai salon : recrues, as aguerris et parfois un Dragon l\u00E9gendaire c\u00F4te \u00E0 c\u00F4te.",
        L"Dragon", L"Des MechWarriors mercenaires l\u00E9gendaires. Ils lisent chacun de vos gestes, frappent ensemble et ne l\u00E2chent jamais rien.",
        L"Bots de cette \u00E9quipe. Une \u00E9quipe compte 6 joueurs, vous compris ; vous rejoignez le camp que les nombres laissent incomplet.",
        L"Bots adversaires, jusqu'\u00E0 11. Non : vous jouez seul sur la carte.",
        L"Grinder se joue \u00E0 deux en coop\u00E9ration : un seul bot partenaire au plus."
    },
    /* German */
    {
        L"Bots:", L"Rote Bots:", L"Blaue Bots:", L"Bot-Stufe:", L"Aus",
        L"Rekrut", L"Regul\u00E4r", L"Veteran", L"Elite", L"Gemischt",
        L"Frisch von der Akademie. Z\u00F6gern beim Schuss und schnell aus der Fassung.", L"Linienpiloten, die ihre Maschine kennen, aber selten \u00FCberraschen.", L"Abgeh\u00E4rtete Piloten. Sie flankieren, suchen Deckung und bestrafen Fehler.", L"Die t\u00F6dlichsten Asse der Inneren Sph\u00E4re. Keine Gnade.", L"Eine echte Lobby: gr\u00FCne Rekruten, erfahrene Asse und mitunter ein legend\u00E4rer Dragoner Seite an Seite.",
        L"Dragoner", L"Legend\u00E4re S\u00F6ldner-MechKrieger. Sie durchschauen jeden Zug, schlagen gemeinsam zu und lassen nie locker.",
        L"Bots in diesem Team. Ein Team hat 6 Spieler, Sie eingeschlossen; Sie kommen auf die Seite, die die Zahlen k\u00FCrzer lassen.",
        L"Bot-Gegner, bis zu 11. Aus: Sie spielen die Karte allein.",
        L"Grinder ist Koop f\u00FCr zwei: h\u00F6chstens ein Bot als Partner."
    },
    /* Italian */
    {
        L"Bot:", L"Bot Rossi:", L"Bot Blu:", L"Livello Bot:", L"Disattivo",
        L"Recluta", L"Regolare", L"Veterano", L"\u00C9lite", L"Misto",
        L"Appena usciti dall'accademia. Lenti a sparare e facili da scuotere.", L"Piloti di linea che conoscono la loro macchina, ma sorprendono di rado.", L"Piloti temprati. Aggirano, si coprono e puniscono gli errori.", L"Gli assi pi\u00F9 letali della Sfera Interna. Nessuna piet\u00E0.", L"Una vera lobby: reclute, assi temprati e a volte un Dragone leggendario fianco a fianco.",
        L"Dragone", L"MechWarrior mercenari leggendari. Leggono ogni tua mossa, colpiscono all'unisono e non mollano mai.",
        L"Bot di questa squadra. Una squadra conta 6 giocatori, te compreso; entri nella squadra che i numeri lasciano pi\u00F9 corta.",
        L"Bot avversari, fino a 11. Disattivo: giochi la mappa da solo.",
        L"Grinder \u00E8 cooperativo per due: al massimo un bot compagno."
    },
    /* Japanese: \u30DC\u30C3\u30C8 / \u30EC\u30C3\u30C9\u30DC\u30C3\u30C8 / \u30D6\u30EB\u30FC\u30DC\u30C3\u30C8 / \u30DC\u30C3\u30C8\u306E\u5F37\u3055 / \u30AA\u30D5 /
     * \u65B0\u5175 / \u901A\u5E38 / \u30D9\u30C6\u30E9\u30F3 / \u30A8\u30EA\u30FC\u30C8 */
    {
        L"\u30DC\u30C3\u30C8\uFF1A",
        L"\u30EC\u30C3\u30C9\u30DC\u30C3\u30C8\uFF1A",
        L"\u30D6\u30EB\u30FC\u30DC\u30C3\u30C8\uFF1A",
        L"\u30DC\u30C3\u30C8\u306E\u5F37\u3055\uFF1A",
        L"\u30AA\u30D5",
        L"\u65B0\u5175",
        L"\u901A\u5E38",
        L"\u30D9\u30C6\u30E9\u30F3",
        L"\u30A8\u30EA\u30FC\u30C8",
        L"\u30DF\u30C3\u30AF\u30B9",
        L"\u58EB\u5B98\u5B66\u6821\u3092\u51FA\u305F\u3070\u304B\u308A\u3002\u53CD\u5FDC\u304C\u9045\u304F\u3001\u3059\u3050\u306B\u52D5\u63FA\u3059\u308B\u3002",
        L"\u6A5F\u4F53\u3092\u77E5\u308B\u6B63\u898F\u30D1\u30A4\u30ED\u30C3\u30C8\u3002\u3060\u304C\u610F\u5916\u6027\u306F\u306A\u3044\u3002",
        L"\u6B74\u6226\u306E\u30D1\u30A4\u30ED\u30C3\u30C8\u3002\u5074\u9762\u3092\u7A81\u304D\u3001\u906E\u853D\u3092\u4F7F\u3044\u3001\u30DF\u30B9\u3092\u9003\u3055\u306A\u3044\u3002",
        L"\u30A4\u30F3\u30CA\u30FC\u30B9\u30D5\u30A3\u30A2\u6700\u5F37\u306E\u30A8\u30FC\u30B9\u3002\u5BB9\u8D66\u306F\u306A\u3044\u3002",
        L"\u672C\u7269\u306E\u30ED\u30D3\u30FC\uFF1A\u65B0\u5175\u3001\u6B74\u6226\u306E\u30A8\u30FC\u30B9\u3001\u305D\u3057\u3066\u6642\u306B\u4F1D\u8AAC\u306E\u30C9\u30E9\u30B0\u30FC\u30F3\u304C\u5165\u308A\u6DF7\u3058\u308B\u3002",
        L"\u30C9\u30E9\u30B0\u30FC\u30F3", L"\u4F1D\u8AAC\u306E\u50AD\u5175\u30E1\u30C3\u30AF\u30A6\u30A9\u30EA\u30A2\u30FC\u3002\u3042\u3089\u3086\u308B\u52D5\u304D\u3092\u8AAD\u307F\u3001\u9023\u643A\u3057\u3066\u653B\u3081\u3001\u6C7A\u3057\u3066\u624B\u3092\u7DE9\u3081\u306A\u3044\u3002",
        L"\u3053\u306E\u30C1\u30FC\u30E0\u306E\u30DC\u30C3\u30C8\u30021\u30C1\u30FC\u30E0\u306F\u81EA\u5206\u3092\u542B\u3081\u30666\u4EBA\u3002\u4EBA\u6570\u306E\u5C11\u306A\u3044\u5074\u306B\u5165\u308A\u307E\u3059\u3002",
        L"\u6575\u30DC\u30C3\u30C8\u306F\u6700\u592711\u4F53\u3002\u30AA\u30D5\u306B\u3059\u308B\u3068\u30DE\u30C3\u30D7\u3092\u4E00\u4EBA\u3067\u30D7\u30EC\u30A4\u3057\u307E\u3059\u3002",
        L"\u30B0\u30E9\u30A4\u30F3\u30C0\u30FC\u306F2\u4EBA\u5354\u529B\u30D7\u30EC\u30A4\uFF1A\u5473\u65B9\u30DC\u30C3\u30C8\u306F\u6700\u59271\u4F53\u3002"
    },
    /* Spanish */
    {
        L"Bots:", L"Bots Rojos:", L"Bots Azules:", L"Nivel de Bots:", L"Desactivado",
        L"Recluta", L"Regular", L"Veterano", L"\u00C9lite", L"Mixto",
        L"Reci\u00E9n salidos de la academia. Lentos con el gatillo y f\u00E1ciles de alterar.", L"Pilotos de l\u00EDnea que conocen su m\u00E1quina, pero rara vez sorprenden.", L"Pilotos curtidos. Flanquean, se cubren y castigan los errores.", L"Los ases m\u00E1s letales de la Esfera Interior. Sin piedad.", L"Una partida real: novatos, ases curtidos y alg\u00FAn Drag\u00F3n legendario codo con codo.",
        L"Drag\u00F3n", L"Legendarios MechWarriors mercenarios. Leen cada movimiento, atacan como uno solo y nunca dan tregua.",
        L"Bots de este equipo. Un equipo tiene 6 jugadores, t\u00FA incluido; entras en el bando que los n\u00FAmeros dejan corto.",
        L"Bots rivales, hasta 11. Desactivado: juegas el mapa solo.",
        L"Grinder es cooperativo para dos: como m\u00E1ximo un bot compa\u00F1ero."
    }
};

static const wchar_t *const ma2_bot_callsigns[] = {
    L"Kerensky",
    L"Vortex",
    L"Sabre",
    L"Wraith",
    L"Ember",
    L"Cobra",
    L"Hellcat",
    L"Ironside",
    L"Raptor",
    L"Nomad",
    L"Ghost",
    L"Viper",
    L"Falcon",
    L"Talon",
    L"Striker",
    L"Blackjack",
    L"Havoc",
    L"Tempest",
    L"Anvil",
    L"Hornet",
    L"Cutlass",
    L"Mercer",
    L"Rook",
    L"Cinder",
    L"Stormcrow",
    L"Marauder",
    L"Gunnar",
    L"Obsidian"
};

#define MA2_BOT_CALLSIGN_COUNT ((int)(sizeof(ma2_bot_callsigns) / sizeof(ma2_bot_callsigns[0])))

const wchar_t *ma2_bot_text(int text, int language)
{
    if (text < 0 || text >= MA2_TEXT_COUNT)
        return NULL;
    if (language < 0 || language >= MA2_LANG_COUNT)
        language = MA2_LANG_ENGLISH;
    return ma2_bot_text_table[language][text];
}

int ma2_bot_callsign_count(void)
{
    return MA2_BOT_CALLSIGN_COUNT;
}

const wchar_t *ma2_bot_callsign(int index)
{
    int n = MA2_BOT_CALLSIGN_COUNT;
    int i = index % n;
    if (i < 0)
        i += n;
    return ma2_bot_callsigns[i];
}
