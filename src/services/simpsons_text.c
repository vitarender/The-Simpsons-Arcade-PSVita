/*
 * The game's texts that tell the player to touch, swipe, tilt or shake
 * become texts about the PS Vita's buttons (services/simpsons.c installs it).
 *
 * The texts are res/<language>.lproj/strings_generic.bin of the bundle (read
 * by LocaleManager::loadStrings with DataInputStream.readUTF): the magic
 * "\xabStrings\xbb\r\n\x1a\n", the language as a Java UTF string (u16 length,
 * big-endian, then UTF-8), a big-endian int32 count (146) and the strings.
 * At start each language's file is read, the strings below are replaced, and
 * the result is written to DATA_DIR/strings/<language>.bin, which the VFS
 * serves in place of the bundle's file (vfs_override). The bundle itself is
 * never changed.
 *
 * Button symbols are private-use characters that services/simpsons_glyphs.c
 * draws as the Vita's button icons (U+E000 cross ... U+E00B, see
 * simpsons.h): ENTER and BACK follow the system's enter-button setting.
 *
 * Replaced strings (English ids): 63 "Tap Screen To Continue", 92 HOW TO
 * PLAY (the paragraphs about controls only; the Japanese text has more
 * paragraphs, so each language lists its own), 137 the Inflato Head help,
 * 138 the Donut Dreams help, 139 "Shake device to escape!", 140 "Tilt device
 * to control Homer!", 142 "Swipe left and right to revive Homer!", 143 the
 * charge attack hint.
 */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "log.h"
#include "services.h"
#include "simpsons.h"

#define NSTRINGS 146
#define HOW_TO_PLAY 92
#define TEXT_VER 1   /* bump when patched strings change: cached copies are regenerated */

typedef struct {
	int id;            /* string id, or HOW_TO_PLAY with para >= 0 */
	int para;          /* paragraph of string 92 ("||"-separated), -1 for a whole string */
	const char *text;
} text_patch;

typedef struct {
	const char *lang;  /* the .lproj folder (and the file's language field) */
	const text_patch *patches;
} lang_patches;

/* ---- English ------------------------------------------------------------------------- */

static const text_patch en[] = {
	{ 63, -1, "Press " BTN_ENTER " to Continue" },
	{ 92, 1, "Move Homer with the left stick " BTN_LSTICK " or the directional buttons " BTN_DPAD "." },
	{ 92, 2, "Press " BTN_SQUARE " to attack. Three hits in a row unleash a combo attack." },
	{ 92, 3, "Press " BTN_SQUARE " next to a downed enemy to do a ground attack." },
	{ 92, 4, "Move over a dizzy enemy to grab them. While holding someone press " BTN_SQUARE
	         " to do a punch-throw combo or press the opposite direction to throw." },
	{ 92, 5, "Hold " BTN_SQUARE " and then release it to make Homer do a charge attack. Some enemies can only be "
	         "defeated with charge attacks and weapons." },
	{ 92, 6, "Press " BTN_CROSS " to jump. Press " BTN_SQUARE " when Homer is jumping to do a belly flop attack." },
	{ 92, 9, "Press " BTN_START " to pause." },
	{ 92, 11, "Press " BTN_CROSS " or " BTN_SQUARE " again and again to inflate your balloon. Beat your opponents to "
	          "earn an extra continue." },
	{ 92, 13, "Steer with the left stick " BTN_LSTICK " to eat donuts and avoid broccoli. Earn a continue for every "
	          "12 donuts." },
	{ 137, -1, "Press " BTN_CROSS " or " BTN_SQUARE " again and again to inflate your balloon. Beat your opponents to "
	           "earn a continue." },
	{ 138, -1, "Steer with the left stick " BTN_LSTICK " to eat donuts and avoid broccoli. Earn a continue for every "
	           "12 donuts." },
	{ 139, -1, "Shake the left stick " BTN_LSTICK " to escape!" },
	{ 140, -1, "Steer Homer with the left stick " BTN_LSTICK "!" },
	{ 142, -1, "Press " BTN_L " and " BTN_R " in turn to revive Homer!" },
	{ 143, -1, "Hold " BTN_SQUARE " then release it for a charge attack. Some enemies can only be defeated with a "
	           "charge attack or weapons." },
	{ -1, -1, NULL },
};

/* ---- French ------------------------------------------------------------------------ */

static const text_patch fr[] = {
	{ 63, -1, "Appuie sur " BTN_ENTER " pour continuer" },
	{ 92, 1, "D\xc3\xa9place Homer avec le joystick gauche " BTN_LSTICK " ou les touches directionnelles " BTN_DPAD "." },
	{ 92, 2, "Appuie sur " BTN_SQUARE " pour attaquer. Trois frappes d\xe2\x80\x99" "affil\xc3\xa9" "e d\xc3\xa9"
	         "clenchent une attaque combo." },
	{ 92, 3, "Appuie sur " BTN_SQUARE " pr\xc3\xa8s d\xe2\x80\x99un ennemi \xc3\xa0 terre pour effectuer une attaque "
	         "au sol." },
	{ 92, 4, "Approche-toi d\xe2\x80\x99un adversaire assomm\xc3\xa9 pour l\xe2\x80\x99" "attraper. Quand tu as attrap"
	         "\xc3\xa9 quelqu\xe2\x80\x99un, appuie sur " BTN_SQUARE " pour activer un combo frappe/projection ou appuie "
	         "dans la direction oppos\xc3\xa9" "e pour le lancer." },
	{ 92, 5, "Maintiens " BTN_SQUARE " puis rel\xc3\xa2" "che-le pour effectuer une attaque sp\xc3\xa9" "ciale. Certains "
	         "ennemis peuvent uniquement \xc3\xaatre vaincus avec des attaques sp\xc3\xa9" "ciales et des armes." },
	{ 92, 6, "Appuie sur " BTN_CROSS " pour sauter. Appuie sur " BTN_SQUARE " pendant un saut pour donner des coups "
	         "de ventre." },
	{ 92, 9, "Appuie sur " BTN_START " pour mettre le jeu en pause." },
	{ 92, 11, "Appuie plusieurs fois sur " BTN_CROSS " ou " BTN_SQUARE " pour gonfler ton ballon. D\xc3\xa9"
	          "barrasse-toi de tes adversaires pour gagner des Continue bonus." },
	{ 92, 13, "Dirige-toi avec le joystick gauche " BTN_LSTICK " pour manger des donuts et \xc3\xa9viter les brocolis. "
	          "Tu gagnes un nouveau Continue tous les 12\xc2\xa0" "donuts." },
	{ 137, -1, "Appuie plusieurs fois sur " BTN_CROSS " ou " BTN_SQUARE " pour gonfler ton ballon." },
	{ 138, -1, "Dirige-toi avec le joystick gauche " BTN_LSTICK ", mange des donuts et \xc3\xa9vite les brocolis pour "
	           "gagner des Continues\xc2\xa0!" },
	{ 139, -1, "Secoue le joystick gauche " BTN_LSTICK " pour t\xe2\x80\x99\xc3\xa9" "chapper\xc2\xa0!" },
	{ 140, -1, "Dirige Homer avec le joystick gauche " BTN_LSTICK "\xc2\xa0!" },
	{ 142, -1, "Appuie sur " BTN_L " et " BTN_R " \xc3\xa0 tour de r\xc3\xb4le pour r\xc3\xa9" "animer Homer\xc2\xa0!" },
	{ 143, -1, "Maintiens " BTN_SQUARE " puis rel\xc3\xa2" "che-le pour lancer une attaque charg\xc3\xa9" "e. Certains "
	           "ennemis ne sont vuln\xc3\xa9rables qu'aux attaques charg\xc3\xa9" "es ou aux armes." },
	{ -1, -1, NULL },
};

/* ---- Italian ----------------------------------------------------------------------- */

static const text_patch it[] = {
	{ 63, -1, "Premi " BTN_ENTER " per continuare" },
	{ 92, 1, "Usa la levetta sinistra " BTN_LSTICK " o i tasti direzionali " BTN_DPAD " per far muovere Homer." },
	{ 92, 2, "Premi " BTN_SQUARE " per attaccare. Tre colpi di fila attivano una combo di attacco." },
	{ 92, 3, "Premi " BTN_SQUARE " in prossimit\xc3\xa0 di un nemico atterrato per un attacco a terra." },
	{ 92, 4, "Quando il nemico \xc3\xa8 stordito, avvicinati per afferrarlo. Mentre lo stai afferrando, premi "
	         BTN_SQUARE " per attivare una combo pugno-lancio o premi nella direzione opposta per lanciarlo." },
	{ 92, 5, "Tieni premuto " BTN_SQUARE " e quindi rilascia per un attacco con carica di Homer. Alcuni nemici possono "
	         "essere sconfitti solo utilizzando armi o attacchi con carica." },
	{ 92, 6, "Premi " BTN_CROSS " per saltare. Mentre Homer salta, premi " BTN_SQUARE " per dare una spanciata." },
	{ 92, 9, "Premi " BTN_START " per mettere in pausa." },
	{ 92, 11, "Premi ripetutamente " BTN_CROSS " o " BTN_SQUARE " per gonfiare il pallone. Sconfiggi gli avversari "
	          "per ottenere dei \"continua\" extra." },
	{ 92, 13, "Usa la levetta sinistra " BTN_LSTICK " per mangiare le ciambelle ed evitare i broccoli. Ottieni un "
	          "\"continua\" ogni 12 ciambelle." },
	{ 137, -1, "Premi ripetutamente " BTN_CROSS " o " BTN_SQUARE " per gonfiare prima il pallone!" },
	{ 138, -1, "Usa la levetta sinistra " BTN_LSTICK ": mangia ciambelle ed evita i broccoli per guadagnare "
	           "\"continua\"!" },
	{ 139, -1, "Scuoti la levetta sinistra " BTN_LSTICK " per liberarti!" },
	{ 140, -1, "Usa la levetta sinistra " BTN_LSTICK " per dirigere Homer!" },
	{ 142, -1, "Premi " BTN_L " e " BTN_R " alternandoli per riportare Homer in vita!" },
	{ 143, -1, "Tieni premuto " BTN_SQUARE ", quindi rilascia per un attacco con carica. Alcuni nemici possono essere "
	           "sconfitti solo tramite carica o armi." },
	{ -1, -1, NULL },
};

/* ---- German ------------------------------------------------------------------------ */

static const text_patch de[] = {
	{ 63, -1, "Zum Fortfahren " BTN_ENTER " dr\xc3\xbc" "cken" },
	{ 92, 1, "Bewege Homer mit dem linken Stick " BTN_LSTICK " oder den Richtungstasten " BTN_DPAD "." },
	{ 92, 2, "Dr\xc3\xbc" "cke " BTN_SQUARE ", um anzugreifen. Drei Treffer nacheinander ergeben einen Combo-Angriff." },
	{ 92, 3, "Dr\xc3\xbc" "cke in der N\xc3\xa4he eines niedergestreckten Gegners " BTN_SQUARE ", um einen "
	         "Bodenangriff auszuf\xc3\xbchren." },
	{ 92, 4, "Bewege dich \xc3\xbc" "ber einen benommenen Gegner, um ihn zu greifen. W\xc3\xa4hrend du einen Gegner "
	         "festh\xc3\xa4ltst, dr\xc3\xbc" "cke " BTN_SQUARE " f\xc3\xbcr eine Schlag-Wurf-Combo oder dr\xc3\xbc" "cke "
	         "die entgegengesetzte Richtung, um ihn zu werfen." },
	{ 92, 5, "Halte " BTN_SQUARE " gedr\xc3\xbc" "ckt und lass die Taste dann los, damit Homer einen aufgeladenen "
	         "Angriff ausf\xc3\xbchrt. Einige Gegner k\xc3\xb6nnen nur mit aufgeladenen Angriffen und Waffen besiegt "
	         "werden." },
	{ 92, 6, "Dr\xc3\xbc" "cke " BTN_CROSS ", um zu springen. Dr\xc3\xbc" "cke " BTN_SQUARE ", wenn Homer springt, um "
	         "einen Bauchklatscher-Angriff auszuf\xc3\xbchren." },
	{ 92, 8, "Dein Punkte-Multiplikator steigt mit jedem Gegner, den Homer besiegt, ohne getroffen zu werden. Dr\xc3\xbc"
	         "cke " BTN_START ", um das Spiel zu unterbrechen." },
	{ 92, 10, "Dr\xc3\xbc" "cke wiederholt " BTN_CROSS " oder " BTN_SQUARE ", um deinen Ballon aufzublasen. Schlage "
	          "deine Gegner, um einen Fortsetzungsbonus zu bekommen." },
	{ 92, 12, "Steuere mit dem linken Stick " BTN_LSTICK ", um Donuts zu essen und dem Brokkoli auszuweichen. F\xc3\xbcr "
	          "alle 12 Donuts bekommst du einen Fortsetzungsbonus." },
	{ 137, -1, "Dr\xc3\xbc" "cke wiederholt " BTN_CROSS " oder " BTN_SQUARE ", um den Ballon aufzublasen." },
	{ 138, -1, "Steuere mit dem linken Stick " BTN_LSTICK ": Iss Donuts und meide Brokkoli, um Fortsetzungen zu "
	           "verdienen." },
	{ 139, -1, "R\xc3\xbcttle am linken Stick " BTN_LSTICK ", um abzuhauen!" },
	{ 140, -1, "Steuere Homer mit dem linken Stick " BTN_LSTICK "!" },
	{ 142, -1, "Dr\xc3\xbc" "cke abwechselnd " BTN_L " und " BTN_R ", um Homer wiederzubeleben!" },
	{ 143, -1, "F\xc3\xbcr einen aufgeladenen Angriff " BTN_SQUARE " gedr\xc3\xbc" "ckt halten und dann loslassen." },
	{ -1, -1, NULL },
};

/* ---- Spanish ----------------------------------------------------------------------- */

static const text_patch es[] = {
	{ 63, -1, "Pulsa " BTN_ENTER " para continuar" },
	{ 92, 1, "Mueve a Homer con el joystick izquierdo " BTN_LSTICK " o los botones de direcci\xc3\xb3n " BTN_DPAD "." },
	{ 92, 2, "Pulsa " BTN_SQUARE " para atacar. Si consigues tres golpes seguidos ejecutar\xc3\xa1s un combo." },
	{ 92, 3, "Pulsa " BTN_SQUARE " junto a un enemigo agachado para realizar un ataque bajo." },
	{ 92, 4, "Ac\xc3\xa9rcate a un enemigo mareado para agarrarlo. Cuando est\xc3\xa9s agarrando a alguien, pulsa "
	         BTN_SQUARE " para dar pu\xc3\xb1" "etazos o pulsa en la direcci\xc3\xb3n contraria para lanzarlo." },
	{ 92, 5, "Mant\xc3\xa9n pulsado " BTN_SQUARE " y su\xc3\xa9ltalo para realizar un ataque de carga. Algunos enemigos "
	         "solo pueden ser derrotados con armas o mediante ataques de carga." },
	{ 92, 6, "Pulsa " BTN_CROSS " para saltar. Pulsa " BTN_SQUARE " durante un salto para realizar un ataque con la "
	         "barriga." },
	{ 92, 9, "Pulsa " BTN_START " para pausar la partida." },
	{ 92, 11, "Pulsa " BTN_CROSS " o " BTN_SQUARE " repetidamente para hinchar el globo. Derrota a tus rivales para "
	          "conseguir una continuaci\xc3\xb3n." },
	{ 92, 13, "Mu\xc3\xa9vete con el joystick izquierdo " BTN_LSTICK " para comer rosquillas y esquivar el br\xc3\xa9"
	          "col. Por cada 12 rosquillas consigues una continuaci\xc3\xb3n." },
	{ 137, -1, "Pulsa " BTN_CROSS " o " BTN_SQUARE " repetidamente para hinchar el globo. Derrota a tus rivales para "
	           "conseguir una continuaci\xc3\xb3n." },
	{ 138, -1, "Mu\xc3\xa9vete con el joystick izquierdo " BTN_LSTICK " para comer rosquillas y esquivar el br\xc3\xa9"
	           "col. Por cada 12 rosquillas consigues una continuaci\xc3\xb3n." },
	{ 139, -1, "\xc2\xa1" "Agita el joystick izquierdo " BTN_LSTICK " para escapar!" },
	{ 140, -1, "\xc2\xa1" "Controla a Homer con el joystick izquierdo " BTN_LSTICK "!" },
	{ 142, -1, "\xc2\xa1" "Pulsa " BTN_L " y " BTN_R " alternativamente para reanimar a Homer!" },
	{ 143, -1, "Mant\xc3\xa9n pulsado " BTN_SQUARE " y su\xc3\xa9ltalo para realizar un ataque de carga. Algunos "
	           "enemigos solo pueden ser derrotados con armas o mediante ataques de carga." },
	{ -1, -1, NULL },
};

/* ---- Japanese (its HOW TO PLAY has 24 paragraphs) ---------------------------------- */

static const text_patch ja[] = {
	{ 63, -1, BTN_ENTER "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x81\xa7\xe7\xb6\x9a\xe8\xa1\x8c" },   /* ボタンで続行 */
	/* 左スティックまたは方向キーでホーマーを移動させます。 */
	{ 92, 1, "\xe5\xb7\xa6\xe3\x82\xb9\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x83\xe3\x82\xaf" BTN_LSTICK
	         "\xe3\x81\xbe\xe3\x81\x9f\xe3\x81\xaf\xe6\x96\xb9\xe5\x90\x91\xe3\x82\xad\xe3\x83\xbc" BTN_DPAD
	         "\xe3\x81\xa7\xe3\x83\x9b\xe3\x83\xbc\xe3\x83\x9e\xe3\x83\xbc\xe3\x82\x92\xe7\xa7\xbb\xe5\x8b\x95\xe3\x81\x95"
	         "\xe3\x81\x9b\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* □ボタンで攻撃できます。 */
	{ 92, 2, BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x81\xa7\xe6\x94\xbb\xe6\x92\x83\xe3\x81\xa7\xe3\x81\x8d"
	         "\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* 倒れている敵の隣で□ボタンを押すと追加攻撃ができます。 */
	{ 92, 4, "\xe5\x80\x92\xe3\x82\x8c\xe3\x81\xa6\xe3\x81\x84\xe3\x82\x8b\xe6\x95\xb5\xe3\x81\xae\xe9\x9a\xa3\xe3\x81\xa7"
	         BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x82\x92\xe6\x8a\xbc\xe3\x81\x99\xe3\x81\xa8\xe8\xbf\xbd"
	         "\xe5\x8a\xa0\xe6\x94\xbb\xe6\x92\x83\xe3\x81\x8c\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* 相手を掴んでいる状態で□ボタンを押すと、パンチ-投げコンボを行う事ができます。 */
	{ 92, 6, "\xe7\x9b\xb8\xe6\x89\x8b\xe3\x82\x92\xe6\x8e\xb4\xe3\x82\x93\xe3\x81\xa7\xe3\x81\x84\xe3\x82\x8b\xe7\x8a\xb6"
	         "\xe6\x85\x8b\xe3\x81\xa7" BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x82\x92\xe6\x8a\xbc\xe3\x81\x99"
	         "\xe3\x81\xa8\xe3\x80\x81\xe3\x83\x91\xe3\x83\xb3\xe3\x83\x81-\xe6\x8a\x95\xe3\x81\x92\xe3\x82\xb3\xe3\x83\xb3"
	         "\xe3\x83\x9c\xe3\x82\x92\xe8\xa1\x8c\xe3\x81\x86\xe4\xba\x8b\xe3\x81\x8c\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\xbe"
	         "\xe3\x81\x99\xe3\x80\x82" },
	/* 相手を掴んでいる時に逆方向を入れると相手を投げる事ができます。 */
	{ 92, 7, "\xe7\x9b\xb8\xe6\x89\x8b\xe3\x82\x92\xe6\x8e\xb4\xe3\x82\x93\xe3\x81\xa7\xe3\x81\x84\xe3\x82\x8b\xe6\x99\x82"
	         "\xe3\x81\xab\xe9\x80\x86\xe6\x96\xb9\xe5\x90\x91\xe3\x82\x92\xe5\x85\xa5\xe3\x82\x8c\xe3\x82\x8b\xe3\x81\xa8"
	         "\xe7\x9b\xb8\xe6\x89\x8b\xe3\x82\x92\xe6\x8a\x95\xe3\x81\x92\xe3\x82\x8b\xe4\xba\x8b\xe3\x81\x8c\xe3\x81\xa7"
	         "\xe3\x81\x8d\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* ダッシュアタックをするには□ボタンを長押ししてから離してください。... */
	{ 92, 8, "\xe3\x83\x80\xe3\x83\x83\xe3\x82\xb7\xe3\x83\xa5\xe3\x82\xa2\xe3\x82\xbf\xe3\x83\x83\xe3\x82\xaf\xe3\x82\x92"
	         "\xe3\x81\x99\xe3\x82\x8b\xe3\x81\xab\xe3\x81\xaf" BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x82\x92"
	         "\xe9\x95\xb7\xe6\x8a\xbc\xe3\x81\x97\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x8b\xe3\x82\x89\xe9\x9b\xa2\xe3\x81\x97"
	         "\xe3\x81\xa6\xe3\x81\x8f\xe3\x81\xa0\xe3\x81\x95\xe3\x81\x84\xe3\x80\x82\xe3\x83\x80\xe3\x83\x83\xe3\x82\xb7"
	         "\xe3\x83\xa5\xe3\x82\xa2\xe3\x82\xbf\xe3\x83\x83\xe3\x82\xaf\xe3\x82\x84\xe6\xad\xa6\xe5\x99\xa8\xe3\x82\x92"
	         "\xe4\xbd\xbf\xe3\x82\x8f\xe3\x81\xaa\xe3\x81\x84\xe3\x81\xa8\xe5\x80\x92\xe3\x81\x9b\xe3\x81\xaa\xe3\x81\x84"
	         "\xe6\x95\xb5\xe3\x82\x82\xe3\x81\x84\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* ✕ボタンでジャンプができます。ホーマーがジャンプしている間に□ボタンを押すとジャンプ攻撃をします。 */
	{ 92, 9, BTN_CROSS "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x81\xa7\xe3\x82\xb8\xe3\x83\xa3\xe3\x83\xb3\xe3\x83\x97"
	         "\xe3\x81\x8c\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82\xe3\x83\x9b\xe3\x83\xbc\xe3\x83\x9e"
	         "\xe3\x83\xbc\xe3\x81\x8c\xe3\x82\xb8\xe3\x83\xa3\xe3\x83\xb3\xe3\x83\x97\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x84"
	         "\xe3\x82\x8b\xe9\x96\x93\xe3\x81\xab" BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x82\x92\xe6\x8a\xbc"
	         "\xe3\x81\x99\xe3\x81\xa8\xe3\x82\xb8\xe3\x83\xa3\xe3\x83\xb3\xe3\x83\x97\xe6\x94\xbb\xe6\x92\x83\xe3\x82\x92"
	         "\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* STARTボタンでポーズメニューを開きます。 */
	{ 92, 13, BTN_START "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x81\xa7\xe3\x83\x9d\xe3\x83\xbc\xe3\x82\xba\xe3\x83\xa1"
	          "\xe3\x83\x8b\xe3\x83\xa5\xe3\x83\xbc\xe3\x82\x92\xe9\x96\x8b\xe3\x81\x8d\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* ✕ボタンか□ボタンを連打して風船を膨らませましょう。敵に勝てばコンティニューがもらえます。 */
	{ 92, 15, BTN_CROSS "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x81\x8b" BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3"
	          "\xe3\x82\x92\xe9\x80\xa3\xe6\x89\x93\xe3\x81\x97\xe3\x81\xa6\xe9\xa2\xa8\xe8\x88\xb9\xe3\x82\x92\xe8\x86\xa8"
	          "\xe3\x82\x89\xe3\x81\xbe\xe3\x81\x9b\xe3\x81\xbe\xe3\x81\x97\xe3\x82\x87\xe3\x81\x86\xe3\x80\x82\xe6\x95\xb5"
	          "\xe3\x81\xab\xe5\x8b\x9d\xe3\x81\xa6\xe3\x81\xb0\xe3\x82\xb3\xe3\x83\xb3\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x8b"
	          "\xe3\x83\xa5\xe3\x83\xbc\xe3\x81\x8c\xe3\x82\x82\xe3\x82\x89\xe3\x81\x88\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* 左スティックで動いて、ドーナツを食べつつブロッコリーを避けると、ドーナツ12個につきコンティニューが1つもらえます。 */
	{ 92, 17, "\xe5\xb7\xa6\xe3\x82\xb9\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x83\xe3\x82\xaf" BTN_LSTICK
	          "\xe3\x81\xa7\xe5\x8b\x95\xe3\x81\x84\xe3\x81\xa6\xe3\x80\x81\xe3\x83\x89\xe3\x83\xbc\xe3\x83\x8a\xe3\x83\x84"
	          "\xe3\x82\x92\xe9\xa3\x9f\xe3\x81\xb9\xe3\x81\xa4\xe3\x81\xa4\xe3\x83\x96\xe3\x83\xad\xe3\x83\x83\xe3\x82\xb3"
	          "\xe3\x83\xaa\xe3\x83\xbc\xe3\x82\x92\xe9\x81\xbf\xe3\x81\x91\xe3\x82\x8b\xe3\x81\xa8\xe3\x80\x81\xe3\x83\x89"
	          "\xe3\x83\xbc\xe3\x83\x8a\xe3\x83\x84" "12" "\xe5\x80\x8b\xe3\x81\xab\xe3\x81\xa4\xe3\x81\x8d\xe3\x82\xb3\xe3\x83"
	          "\xb3\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x8b\xe3\x83\xa5\xe3\x83\xbc\xe3\x81\x8c" "1" "\xe3\x81\xa4\xe3\x82\x82"
	          "\xe3\x82\x89\xe3\x81\x88\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* ✕ボタンか□ボタンを連打して、風船をふくらませましょう。勝利すればコンティニューがもらえます。 */
	{ 137, -1, BTN_CROSS "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x81\x8b" BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83"
	           "\xb3\xe3\x82\x92\xe9\x80\xa3\xe6\x89\x93\xe3\x81\x97\xe3\x81\xa6\xe3\x80\x81\xe9\xa2\xa8\xe8\x88\xb9\xe3\x82"
	           "\x92\xe3\x81\xb5\xe3\x81\x8f\xe3\x82\x89\xe3\x81\xbe\xe3\x81\x9b\xe3\x81\xbe\xe3\x81\x97\xe3\x82\x87\xe3\x81"
	           "\x86\xe3\x80\x82\xe5\x8b\x9d\xe5\x88\xa9\xe3\x81\x99\xe3\x82\x8c\xe3\x81\xb0\xe3\x82\xb3\xe3\x83\xb3\xe3\x83"
	           "\x86\xe3\x82\xa3\xe3\x83\x8b\xe3\x83\xa5\xe3\x83\xbc\xe3\x81\x8c\xe3\x82\x82\xe3\x82\x89\xe3\x81\x88\xe3\x81"
	           "\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* 左スティックで動いて、ブロッコリーを避けつつドーナツを12個食べるとコンティニューがもらえます。 */
	{ 138, -1, "\xe5\xb7\xa6\xe3\x82\xb9\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x83\xe3\x82\xaf" BTN_LSTICK
	           "\xe3\x81\xa7\xe5\x8b\x95\xe3\x81\x84\xe3\x81\xa6\xe3\x80\x81\xe3\x83\x96\xe3\x83\xad\xe3\x83\x83\xe3\x82\xb3"
	           "\xe3\x83\xaa\xe3\x83\xbc\xe3\x82\x92\xe9\x81\xbf\xe3\x81\x91\xe3\x81\xa4\xe3\x81\xa4\xe3\x83\x89\xe3\x83\xbc"
	           "\xe3\x83\x8a\xe3\x83\x84\xe3\x82\x92" "12" "\xe5\x80\x8b\xe9\xa3\x9f\xe3\x81\xb9\xe3\x82\x8b\xe3\x81\xa8\xe3\x82"
	           "\xb3\xe3\x83\xb3\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x8b\xe3\x83\xa5\xe3\x83\xbc\xe3\x81\x8c\xe3\x82\x82\xe3\x82"
	           "\x89\xe3\x81\x88\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82" },
	/* 左スティックを揺さぶって脱出しましょう！ */
	{ 139, -1, "\xe5\xb7\xa6\xe3\x82\xb9\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x83\xe3\x82\xaf" BTN_LSTICK
	           "\xe3\x82\x92\xe6\x8f\xba\xe3\x81\x95\xe3\x81\xb6\xe3\x81\xa3\xe3\x81\xa6\xe8\x84\xb1\xe5\x87\xba\xe3\x81\x97"
	           "\xe3\x81\xbe\xe3\x81\x97\xe3\x82\x87\xe3\x81\x86\xef\xbc\x81" },
	/* 左スティックでホーマーを操作しよう！ */
	{ 140, -1, "\xe5\xb7\xa6\xe3\x82\xb9\xe3\x83\x86\xe3\x82\xa3\xe3\x83\x83\xe3\x82\xaf" BTN_LSTICK
	           "\xe3\x81\xa7\xe3\x83\x9b\xe3\x83\xbc\xe3\x83\x9e\xe3\x83\xbc\xe3\x82\x92\xe6\x93\x8d\xe4\xbd\x9c\xe3\x81\x97"
	           "\xe3\x82\x88\xe3\x81\x86\xef\xbc\x81" },
	/* LボタンとRボタンを交互に押してホーマーを復活させましょう。 */
	{ 142, -1, BTN_L "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x81\xa8" BTN_R "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x82"
	           "\x92\xe4\xba\xa4\xe4\xba\x92\xe3\x81\xab\xe6\x8a\xbc\xe3\x81\x97\xe3\x81\xa6\xe3\x83\x9b\xe3\x83\xbc\xe3\x83"
	           "\x9e\xe3\x83\xbc\xe3\x82\x92\xe5\xbe\xa9\xe6\xb4\xbb\xe3\x81\x95\xe3\x81\x9b\xe3\x81\xbe\xe3\x81\x97\xe3\x82"
	           "\x87\xe3\x81\x86\xe3\x80\x82" },
	/* ダッシュアタックをするには□ボタンを長押ししてから離してください。... */
	{ 143, -1, "\xe3\x83\x80\xe3\x83\x83\xe3\x82\xb7\xe3\x83\xa5\xe3\x82\xa2\xe3\x82\xbf\xe3\x83\x83\xe3\x82\xaf\xe3\x82\x92"
	           "\xe3\x81\x99\xe3\x82\x8b\xe3\x81\xab\xe3\x81\xaf" BTN_SQUARE "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x82"
	           "\x92\xe9\x95\xb7\xe6\x8a\xbc\xe3\x81\x97\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x8b\xe3\x82\x89\xe9\x9b\xa2\xe3\x81"
	           "\x97\xe3\x81\xa6\xe3\x81\x8f\xe3\x81\xa0\xe3\x81\x95\xe3\x81\x84\xe3\x80\x82" },
	{ -1, -1, NULL },
};

static const lang_patches langs[] = {
	{ "en", en }, { "fr_FR", fr }, { "it", it }, { "de", de }, { "es_ES", es }, { "ja", ja },
};

/* ---- the file -------------------------------------------------------------------------- */

static const uint8_t MAGIC[13] = { 0xab, 'S', 't', 'r', 'i', 'n', 'g', 's', 0xbb, '\r', '\n', 0x1a, '\n' };

typedef struct {
	char *s;   /* malloc'ed UTF-8 */
	int n;
} jstr;

static uint8_t *read_all(const char *path, int *size)
{
	SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0)
		return NULL;
	int n = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
	sceIoLseek(fd, 0, SCE_SEEK_SET);
	uint8_t *b = n > 0 ? malloc(n) : NULL;
	if (b && sceIoRead(fd, b, n) != n) {
		free(b);
		b = NULL;
	}
	sceIoClose(fd);
	*size = n;
	return b;
}

static int get_utf(const uint8_t *b, int size, int *p, jstr *out)
{
	if (*p + 2 > size)
		return -1;
	int n = (b[*p] << 8) | b[*p + 1];
	if (*p + 2 + n > size)
		return -1;
	out->s = malloc(n + 1);
	memcpy(out->s, b + *p + 2, n);
	out->s[n] = 0;
	out->n = n;
	*p += 2 + n;
	return 0;
}

static void put_utf(uint8_t **o, const char *s)
{
	int n = (int)strlen(s);
	(*o)[0] = (uint8_t)(n >> 8);
	(*o)[1] = (uint8_t)n;
	memcpy(*o + 2, s, n);
	*o += 2 + n;
}

/* string 92 with paragraph `para` replaced */
static char *replace_para(const char *s, int para, const char *text)
{
	size_t cap = strlen(s) + strlen(text) + 1;
	char *out = malloc(cap), *w = out;
	const char *p = s;
	for (int k = 0;; k++) {
		const char *e = strstr(p, "||");
		size_t len = e ? (size_t)(e - p) : strlen(p);
		const char *src = k == para ? text : p;
		size_t sl = k == para ? strlen(text) : len;
		memcpy(w, src, sl);
		w += sl;
		if (!e)
			break;
		memcpy(w, "||", 2);
		w += 2;
		p = e + 2;
	}
	*w = 0;
	return out;
}

static int patch_language(const lang_patches *lp)
{
	char ios[256], host[300], out_path[256], rel[96];
	snprintf(out_path, sizeof(out_path), DATA_DIR "/strings/%s_v%d.bin", lp->lang, TEXT_VER);
	snprintf(rel, sizeof(rel), "res/%s.lproj/strings_generic.bin", lp->lang);
	SceIoStat st;
	if (sceIoGetstat(out_path, &st) >= 0 && st.st_size > 0) {
		vfs_override(rel, out_path);
		return 0;
	}
	snprintf(ios, sizeof(ios), IOS_BUNDLE "/res/%s.lproj/strings_generic.bin", lp->lang);
	if (!vfs_host_path(ios, host, sizeof(host)))
		return -1;
	int size = 0;
	uint8_t *b = read_all(host, &size);
	if (!b || size < 19 || memcmp(b, MAGIC, sizeof(MAGIC)) != 0) {
		free(b);
		return -1;
	}
	int p = 13;
	jstr lang = { 0 };
	if (get_utf(b, size, &p, &lang) < 0 || p + 4 > size) {
		free(b);
		return -1;
	}
	int count = (b[p] << 24) | (b[p + 1] << 16) | (b[p + 2] << 8) | b[p + 3];
	p += 4;
	if (count != NSTRINGS) {
		tlog("text: %s has %d strings, not %d: left as it is", lp->lang, count, NSTRINGS);
		free(lang.s);
		free(b);
		return -1;
	}
	jstr *str = calloc(count, sizeof(*str));
	int ok = 1;
	for (int i = 0; i < count && ok; i++)
		ok = get_utf(b, size, &p, &str[i]) == 0;
	free(b);
	int changed = 0;
	for (const text_patch *t = lp->patches; ok && t->text; t++) {
		char *n = t->para >= 0 ? replace_para(str[t->id].s, t->para, t->text) : strdup(t->text);
		if (strlen(n) > 0xffff) {
			free(n);
			continue;
		}
		free(str[t->id].s);
		str[t->id].s = n;
		changed++;
	}
	int total = 13 + 2 + (int)strlen(lang.s) + 4;
	for (int i = 0; ok && i < count; i++)
		total += 2 + (int)strlen(str[i].s);
	uint8_t *o = ok ? malloc(total) : NULL, *w = o;
	if (o) {
		memcpy(w, MAGIC, sizeof(MAGIC));
		w += sizeof(MAGIC);
		put_utf(&w, lang.s);
		*w++ = (uint8_t)(count >> 24);
		*w++ = (uint8_t)(count >> 16);
		*w++ = (uint8_t)(count >> 8);
		*w++ = (uint8_t)count;
		for (int i = 0; i < count; i++)
			put_utf(&w, str[i].s);
	}
	for (int i = 0; i < count; i++)
		free(str[i].s);
	free(str);
	free(lang.s);
	if (!o)
		return -1;
	sceIoMkdir(DATA_DIR "/strings", 0777);
	char tmp[272];
	snprintf(tmp, sizeof(tmp), "%s.tmp", out_path);
	SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	int wrote = fd >= 0 && sceIoWrite(fd, o, total) == total;
	if (fd >= 0)
		sceIoClose(fd);
	free(o);
	if (wrote) {
		sceIoRemove(out_path);
		wrote = sceIoRename(tmp, out_path) >= 0;
	}
	if (!wrote) {
		sceIoRemove(tmp);
		return -1;
	}
	vfs_override(rel, out_path);
	return changed;
}

void simpsons_text_install(void)
{
	char done[128] = "";
	for (unsigned i = 0; i < sizeof(langs) / sizeof(langs[0]); i++) {
		int n = patch_language(&langs[i]);
		char part[24];
		snprintf(part, sizeof(part), " %s:%d", langs[i].lang, n);
		strncat(done, part, sizeof(done) - strlen(done) - 1);
	}
	tlog("text: button texts (strings changed per language):%s", done);
}
