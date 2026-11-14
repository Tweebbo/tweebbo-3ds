// Interface internals: bottom-screen panels (like the windows of the
// web edition) and build mode driven by the console buttons.
#pragma once
#include "common.h"
#include "skin.h"
#include "ui.h"

typedef enum {
  P_ROOM,     /* no window: touch minimap and quick actions */
  P_NAV,      /* room navigator and room creation */
  P_SHOP,     /* catalogue */
  P_HAND,     /* inventory */
  P_ME,       /* my character */
  P_FRIENDS,  /* Friends Console */
  P_CHAT,     /* chat history */
  P_SETTINGS, /* connection, server and help */
  P_LOOK,     /* wardrobe */
  P_ITEM,     /* selected furniture */
  P_ENT,      /* another character */
  P_PETS,     /* pets */
  P_MOVE,     /* one-time move of the character to another device */
  P_IDENTITY, /* private character code: show it and restore another character */
  P_GAME, P_PROFILE, P_CASINO, P_SNOW, P_GAMES, P_RIGHTS,
  P_TRADE,    /* furniture trade with another player */
  P_SUPPORT,  /* donations, Tweebbo Club and chips: what the PC edition offers */
  P_BAR,      /* After Hours Bar: the menu and the held drink */
  P_MUSIC,    /* the room playlist (Jukebox / Trax) */
  P_ACTIONS,  /* expressions and dance styles (Me > Actions), as the web's character panel */
  P_FEEDBACK, P_DOORBELL,
  P_FASTFOOD, P_BATTLE, P_MORE, P_GOPENGUIN, P_FURNITURE,
  P_SERVICE_MENU, P_WIRED_SERVICES, P_WIRED_BOARDS, P_WIRED_CHESTS,
  P_COUNT
} Panel;
void furniture_draw(u64 now);

// Panel area (between the header and the icon bar).
#define HEAD_H 18
void battle_ui_open(void);
void battle_ui_input(u32 down,u32 held,u64 now);
void battle_ui_draw(u64 now);
#define BAR_H 34
#define BAR_Y (BOT_H - BAR_H)
/* Build Desk: a 22 px item strip under the header, the 2.5D room view, and a 30 px action bar
   in place of the toolbar. */
#define BD_STRIP_H 22
#define BD_BAR_H 30
#define BD_MAP_Y (HEAD_H + BD_STRIP_H)
#define BD_MAP_H (BOT_H - BD_BAR_H - BD_MAP_Y)
#define WIN_X 2
#define WIN_Y (HEAD_H + 1)
#define WIN_W (BOT_W - 4)
#define WIN_H (BAR_Y - HEAD_H - 2)
#define TITLE_H 17
/** Content area inside a window. */
#define IN_X (WIN_X + 5)
#define IN_Y (WIN_Y + TITLE_H + 2)
#define IN_W (WIN_W - 10)
#define IN_H (WIN_H - TITLE_H - 7)

/** Button input of the frame for panels (D-Pad and A/B while a window is open). */
typedef struct {
  u32 down, held;
  bool up, dn, left, right, a, b, x, y;
} Keys;
extern Keys K;

void ui_open(Panel p);
Panel ui_panel(void);
void ui_close(void);
void ui_select_item(u32 id);
void ui_select_ent(u32 eid);

/** System keyboard. Returns true when accepted. */
/** Modal confirmation dialog (drawn on top). */
void ui_confirm(const char *text, const char *yes, void (*fn)(void *), void *ctx);

// Panels (ui_panels.c and ui_social.c).
void nav_draw(u64 now);
void nav_opened(void);
void shop_draw(u64 now);
void hand_draw(u64 now);
void item_draw(u64 now);
void friends_draw(u64 now);
void friends_opened(void);
void friends_poll(u64 now);
bool friends_is_blocked(u32 guest);
int friends_badge(void);
void friends_act(const char *action, u32 peer, const char *text);
/** B in an open conversation returns to the chat list (true when it did). */
bool friends_back(void);
void pets_draw(u64 now);

// Build mode (build.c).
bool build_active(void);
/** Places an inventory item (`inv_id`) or moves a placed one (`moving`). */
void build_start(u16 def, u32 inv_id, u32 moving);
void build_cancel(void);
/** Buttons and pad in build mode; true if they were consumed. */
bool build_input(u32 down, u32 held, u64 now);
void build_draw_panel(u64 now);
void build_tap_tile(int x, int y);
/** Build Desk map tap at fractional tile coordinates (walls snap to the nearest wall edge). */
void build_tap_point(float fx, float fy);
/** The live room plan under the Build Desk card: ghost, viewport, players and map taps. */
void ui_build_map(u64 now);
/** Build Desk view zoom: whole room or close to the item (Y). Reset when build mode starts. */
void ui_build_reset(void);
/** Keeps build mode drawing every frame while the stylus pans the view. */
void build_touch_busy(void);
/** "Fits here. A places it." or why it does not fit. */
const char *build_state_text(void);
void ui_build_zoom(void);
bool ui_build_close(void);
/** The server confirmed (ITEM_ADD/UPDATE) or rejected (NOTICE) the placement. */
void build_result(u32 item_id);
void build_notice(void);
/** Mirrors a typed :stackmode command for the placement preview (the server applies it). */
void build_stack_command(const char *text);

void spaces_reset(bool restore);

void games_draw(u64 now);
/** Games hub: Snow Storm and one-on-one challenges with people in the room. */
void games_hub_draw(u64 now);
void hand_select_def(u16 def);

void games_poll(void);
void games_challenge(u32 target);

void profile_open(u32 guest);
void profile_draw(u64 now);

void trade_draw(u64 now);
void support_draw(u64 now);
void identity_draw(u64 now);

void casino_poll(u64 now);
void casino_draw(u64 now);
void casino_close(bool notify);
void casino_notice(const char *text);

void food_open(void);
void food_input(u32 down);
void food_draw(u64 now);
