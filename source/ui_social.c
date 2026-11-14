#include "language.h"
// Friends Console (social.ts): friends with their room, requests, search,
// ignored players and private messages, through /api/social.
#include <3ds.h>
#include <citro2d.h>
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "gfx.h"
#include "net.h"
#include "ui_int.h"
#include "world.h"
#include "osk.h"
#include "music.h"

#define MAX_CONTACTS 64
#define MAX_MESSAGES 100

typedef struct { u32 id; char name[24], room[48], mission[204], last[84]; u64 look; int unread; bool last_mine; s64 last_at; } Contact;
/* lines/widest: cached bubble layout (0 = not measured yet). */
typedef struct { u32 id, sender; s64 created; int lines; float widest; char text[2004]; } Message;

static struct {
  Contact friends[MAX_CONTACTS], incoming[MAX_CONTACTS], outgoing[MAX_CONTACTS], blocked[MAX_CONTACTS], results[MAX_CONTACTS];
  int nf, ni, no, nb, nr;
  int view;  /* 0 friends, 1 requests, 2 search */
  u32 peer;  /* open conversation */
  Message msgs[MAX_MESSAGES];
  int nm, message_page, text_offset;
  int job, msg_job, act_job, search_job, read_job;
  u32 read_peer, read_through;  /* newest message already marked read */
  u64 next_poll;
  bool loaded, push, sent;
  ListState list, chat;
  char query[48], status[96], mission[204];
  float scroll, content;  /* chat thread, pixels */
  bool stick, menu;       /* follow the newest message; ⋯ menu open */
  s64 tz;                 /* console clock minus server UTC, seconds */
} S;

bool friends_is_blocked(u32 guest) {
  for (int i = 0; i < S.nb; i++) if (S.blocked[i].id == guest) return true;
  return false;
}

int friends_badge(void) {
  int n = S.ni;
  for (int i = 0; i < S.nf; i++) n += S.friends[i].unread;
  return n;
}

static int unread_messages(void) {
  int n = 0;
  for (int i = 0; i < S.nf; i++) n += S.friends[i].unread;
  return n;
}

/** Native fonts have no emoji: drop 4-byte UTF-8 sequences, joiners and variation selectors. */
static void strip_emoji(char *s) {
  char *w = s;
  for (const unsigned char *r = (const unsigned char *)s; *r;) {
    if (*r >= 0xf0 && *r <= 0xf4) { r++; while ((*r & 0xc0) == 0x80) r++; continue; }
    if (r[0] == 0xef && r[1] == 0xb8 && r[2] == 0x8f) { r += 3; continue; }
    if (r[0] == 0xe2 && r[1] == 0x80 && r[2] == 0x8d) { r += 3; continue; }
    *w++ = (char)*r++;
  }
  while (w > s && w[-1] == ' ') w--;
  *w = 0;
}

static int parse_contacts(json_t *arr, Contact *out) {
  int n = 0;
  size_t i;
  json_t *v;
  json_array_foreach(arr, i, v) {
    if (n >= MAX_CONTACTS) break;
    Contact *c = &out[n++];
    memset(c, 0, sizeof *c);
    c->id = (u32)json_integer_value(json_object_get(v, "id"));
    snprintf(c->mission,sizeof c->mission,"%s",json_string_value(json_object_get(v,"mission"))?:"");
    c->look = (u64)json_integer_value(json_object_get(v, "look"));
    c->unread = (int)json_integer_value(json_object_get(v, "unread"));
    snprintf(c->name, sizeof c->name, "%s", json_string_value(json_object_get(v, "name")) ?: "?");
    snprintf(c->room, sizeof c->room, "%s", json_string_value(json_object_get(v, "room")) ?: "");
    json_t *last = json_object_get(v, "last");
    if (json_is_object(last)) {
      snprintf(c->last, sizeof c->last, "%s", json_string_value(json_object_get(last, "text")) ?: "");
      strip_emoji(c->last);
      c->last_mine = (u32)json_integer_value(json_object_get(last, "sender")) == W.guest_id;
      c->last_at = (s64)json_integer_value(json_object_get(last, "created"));
    }
  }
  return n;
}

static void load_messages(void);

/** Periodic polling like the web: fast while the console is open, slow in the background. */
void friends_poll(u64 now) {
  if (now == 0) { S.next_poll = 0; S.push = true; return; }
  int before = unread_messages();
  bool first = !S.loaded;
  if (!net_online() || !net_token()[0]) return;
  HttpResult r;
  if (S.job && net_http_result(S.job, &r)) {
    S.job = 0;
    json_error_t err;
    json_t *j = r.body && r.status == 200 ? json_loads(r.body, 0, &err) : NULL;
    if (j) {
      S.nf = parse_contacts(json_object_get(j, "friends"), S.friends);
      // Chats with unread messages first, then the newest conversation (as in the browser).
      for (int a = 1; a < S.nf; a++)
        for (int b = a; b > 0; b--) {
          Contact *p = &S.friends[b - 1], *q = &S.friends[b];
          bool swap = (q->unread > 0) > (p->unread > 0) || ((q->unread > 0) == (p->unread > 0) && q->last_at > p->last_at);
          if (!swap) break;
          Contact tmp = *p; *p = *q; *q = tmp;
        }
      S.ni = parse_contacts(json_object_get(j, "incoming"), S.incoming);
      S.no = parse_contacts(json_object_get(j, "outgoing"), S.outgoing);
      S.nb = parse_contacts(json_object_get(j, "blocked"), S.blocked);
      snprintf(S.mission,sizeof S.mission,"%s",json_string_value(json_object_get(json_object_get(j,"self"),"mission"))?:"");
      // The console clock is local time counted as UTC; the difference to the server is the time zone.
      s64 server = (s64)json_integer_value(json_object_get(j, "now"));
      if (server > 0) S.tz = (s64)llround((double)((s64)time(NULL) - server) / 900.0) * 900;
      S.loaded = true;
      json_decref(j);
    }
    free(r.body);
    int after = unread_messages();
    if (!first && after > before) music_ui_sound("message_new");
    if (S.peer && ui_panel() == P_FRIENDS) load_messages();
  }
  if (S.msg_job && net_http_result(S.msg_job, &r)) {
    S.msg_job = 0;
    json_error_t err;
    json_t *j = r.body && r.status == 200 ? json_loads(r.body, 0, &err) : NULL;
    if (j) {
      u32 previous = S.nm ? S.msgs[S.nm - 1].id : 0;
      S.nm = 0;
      u32 last = 0;
      size_t i;
      json_t *v;
      json_array_foreach(j, i, v) {
        if (S.nm >= MAX_MESSAGES) break;
        Message *m = &S.msgs[S.nm++];
        m->id = (u32)json_integer_value(json_object_get(v, "id"));
        m->sender = (u32)json_integer_value(json_object_get(v, "sender"));
        snprintf(m->text, sizeof m->text, "%s", json_string_value(json_object_get(v, "text")) ?: "");
        strip_emoji(m->text);
        m->created = (s64)json_integer_value(json_object_get(v, "created"));
        m->lines = 0;
        last = m->id;
      }
      // New messages scroll into view when the thread was already at the bottom.
      if (last != previous && S.scroll >= S.content - 2) S.stick = true;
      // Marks seen messages as read (affects the receiver only).
      // Only newer messages are marked, and the reply is collected: an uncollected request
      // kept one of the eight HTTP slots forever, and a long chat used them all up.
      if (last && S.peer && !S.read_job && (S.read_peer != S.peer || last > S.read_through)) {
        char body[96];
        snprintf(body, sizeof body, "{\"action\":\"read\",\"peer\":%u,\"through\":%u}", (unsigned)S.peer, (unsigned)last);
        S.read_job = net_http("POST", "/api/social", body, true);
        if (S.read_job) { S.read_peer = S.peer; S.read_through = last; }
      }
      json_decref(j);
    }
    free(r.body);
  }
  if (S.read_job && net_http_result(S.read_job, &r)) {
    S.read_job = 0;
    if (r.status != 200) S.read_through = 0;  /* try again with the next load */
    free(r.body);
  }
  if (S.act_job && net_http_result(S.act_job, &r)) {
    S.act_job = 0;
    if (r.status == 200 && S.sent) music_ui_sound("message_sent");
    S.sent = false;
    if (r.status != 200) {
      json_error_t err;
      json_t *j = r.body ? json_loads(r.body, 0, &err) : NULL;
      const char *msg = j ? json_string_value(json_object_get(j, "error")) : NULL;
      ui_toast(msg ? msg : r.err[0] ? r.err : TR("Could not connect to the messenger."), now);
      if (j) json_decref(j);
    }
    free(r.body);
    S.next_poll = 0;
  }
  if (S.search_job && net_http_result(S.search_job, &r)) {
    S.search_job = 0;
    json_error_t err;
    json_t *j = r.body && r.status == 200 ? json_loads(r.body, 0, &err) : NULL;
    S.nr = j ? parse_contacts(j, S.results) : 0;
    snprintf(S.status, sizeof S.status, "%s", S.nr ? "" : "Nobody found with that name.");
    if (j) json_decref(j);
    free(r.body);
  }
  bool open = ui_panel() == P_FRIENDS;
  if (!S.job && now >= S.next_poll) {
    S.job = net_http("GET", "/api/social", NULL, true);
    S.next_poll = now + (open ? 3000 : S.push ? 300000 : 30000);
  }
}

void friends_opened(void) {
  S.next_poll = 0;
  S.list.focus = -1;
}

void friends_act(const char *action, u32 peer, const char *text) {
  if (!net_online()) { ui_toast(TR("Connect to the hotel to use the Friends Console."), now_ms()); return; }
  if(S.act_job)return;
  json_t *j=json_pack("{s:s,s:I,s:s}","action",action,"peer",(json_int_t)peer,"text",text?text:"");
  char *body=j?json_dumps(j,JSON_COMPACT):NULL;json_decref(j);
  S.act_job=body?net_http("POST","/api/social",body,true):0;free(body);
  if(!S.act_job)ui_toast(TR("Could not send. Please try again."),now_ms());
}

static void load_messages(void) {
  if (S.msg_job || !S.peer) return;
  char path[64];
  snprintf(path, sizeof path, "/api/social?peer=%u", (unsigned)S.peer);
  S.msg_job = net_http("GET", path, NULL, true);
}

static Contact *find(Contact *list, int n, u32 id) {
  for (int i = 0; i < n; i++) if (list[i].id == id) return &list[i];
  return NULL;
}

static void search_done(const char *q, void *ctx) {
  (void)ctx;
  snprintf(S.query, sizeof S.query, "%s", q);
  char esc[160], path[200];
  int o = 0;
  for (const char *p = q; *p && o < (int)sizeof esc - 4; p++) {
    unsigned char ch = (unsigned char)*p;
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_') esc[o++] = (char)ch;
    else o += snprintf(esc + o, sizeof esc - (size_t)o, "%%%02X", ch);
  }
  esc[o] = 0;
  snprintf(path, sizeof path, "/api/social?q=%s", esc);
  S.search_job = net_http("GET", path, NULL, true);
  snprintf(S.status, sizeof S.status,"%s",TR("Searching…"));
}

static void message_done(const char *text, void *ctx) {
  (void)ctx;
  S.sent = true;
  friends_act("message", S.peer, text);
  S.next_poll = now_ms() + 400;
}

#define CH_YEL 0xffcb00
#define CH_INK 0x1d1400
#define CH_PAPER 0xfffdf3
#define CH_LINE 0xf1e3a6
#define CH_DIM 0x7a6a3a

static void local_time(s64 utc, struct tm *out) {
  time_t t = (time_t)(utc + S.tz);
  struct tm *g = gmtime(&t);
  if (g) *out = *g; else memset(out, 0, sizeof *out);
}
static int day_key(s64 utc) { struct tm tm; local_time(utc, &tm); return (tm.tm_year + 1900) * 1000 + tm.tm_yday; }
/** "14:05" today, "Tue" this week, "12/11" before (the list); always "14:05" in the thread. */
static void when(s64 utc, bool time_only, char *out, size_t n) {
  struct tm tm; local_time(utc, &tm);
  s64 today = day_key((s64)time(NULL) - S.tz), day = day_key(utc);
  if (time_only || day == today) { strftime(out, n, "%H:%M", &tm); return; }
  if (day == day_key((s64)time(NULL) - S.tz - 86400)) { snprintf(out, n, "%s", TR("Yesterday")); return; }
  snprintf(out, n, "%d/%d", tm.tm_mday, tm.tm_mon + 1);
}
static void day_label(s64 utc, char *out, size_t n) {
  s64 now = (s64)time(NULL) - S.tz;
  int d = day_key(utc);
  if (d == day_key(now)) snprintf(out, n, "%s", TR("Today"));
  else if (d == day_key(now - 86400)) snprintf(out, n, "%s", TR("Yesterday"));
  else { struct tm tm; local_time(utc, &tm); snprintf(out, n, "%d/%d/%d", tm.tm_mday, tm.tm_mon + 1, tm.tm_year + 1900); }
}
/** A yellow round button with a black ring (back, more). */
static bool round_button(float cx, float cy, const char *label) {
  C2D_DrawCircleSolid(cx, cy, 0.5f, 10, sk_rgb(CH_INK));
  C2D_DrawCircleSolid(cx, cy, 0.5f, 8.5f, sk_rgb(CH_YEL));
  text_draw(label, cx, cy - 7, 11, sk_rgb(CH_INK), 1);
  return sk_hit(cx - 11, cy - 11, 22, 22);
}
static void bubble(float x, float y, float w, float h, bool mine) {
  fill_round(x - 1, y - 1, w + 2, h + 2, 6, sk_rgb(CH_INK));
  fill_round(x, y, w, h, 5, sk_rgb(mine ? CH_YEL : SK_WHITE));
}
static void open_writer(void) { osk_open(TR("Message"), NULL, 500, message_done, NULL); }

static void conversation(u64 now) {
  Contact *c = find(S.friends, S.nf, S.peer);
  if (!c) { S.peer = 0; return; }
  const float x = IN_X, w = IN_W;
  // Header: back, face, name and presence, Visit room, more.
  fill_rect(x, IN_Y, w, IN_H, sk_rgb(SK_WHITE));
  if (round_button(x + 13, IN_Y + 13, "<")) { S.peer = 0; S.menu = false; return; }
  sk_head(c->look, x + 37, IN_Y + 13);
  sk_text(c->name, x + 58, IN_Y + 1, 11, CH_INK, 0, 114);
  sk_text(c->room[0] ? TR("Online") : TR("Offline"), x + 58, IN_Y + 13, 8, c->room[0] ? SK_GO : CH_DIM, 0, 100);
  if (c->room[0] && sk_go(x + w - 106, IN_Y + 4, 72, 17, TR("Visit room"), strcmp(c->room, public_slug(W.slug)) != 0)) { net_goto(c->room, ""); ui_close(); return; }
  if (round_button(x + w - 14, IN_Y + 13, "...")) S.menu = !S.menu;
  fill_rect(x, IN_Y + 26, w, 2, sk_rgb(CH_YEL));
  float ty = IN_Y + 28, th = IN_H - 28 - 25, tx = x, tw = w;
  if (S.menu) {
    fill_rect(tx, ty, tw, 22, sk_rgb(CH_PAPER));
    if (sk_button(tx + tw - 154, ty + 2, 86, TR("Remove friend"), !S.act_job)) { friends_act("remove", c->id, ""); S.peer = 0; S.menu = false; return; }
    if (sk_button(tx + tw - 64, ty + 2, 60, TR("Ignore"), !S.act_job)) { friends_act("block", c->id, ""); S.peer = 0; S.menu = false; return; }
    ty += 22; th -= 22;
  }
  // Thread: day separators, grouped bubbles (yours yellow on the right), the friend's face, times.
  fill_rect(tx, ty, tw, th, sk_rgb(CH_PAPER));
  bool inside = T.x0 >= tx && T.x0 < tx + tw && T.y0 >= ty && T.y0 < ty + th;
  if (T.held && T.dragging && inside) { S.scroll -= (float)T.dy; S.stick = false; }
  if (K.up) { S.scroll -= 24; S.stick = false; }
  if (K.dn) S.scroll += 24;
  float max = S.content - th;
  if (S.stick || S.scroll > max) S.scroll = max;
  if (S.scroll < 0) S.scroll = 0;
  if (S.scroll >= max - 2) S.stick = true;
  sk_clip(tx, ty, tw, th);
  const float size = 10, line = ceilf(size * 1.3f), maxw = floorf(tw * 0.68f);
  float y = ty + 5 - S.scroll;
  int prev_day = 0;
  if (!S.nm) {
    sk_head(c->look, tx + tw / 2, ty + th / 2 - 14);
    char hi[96]; snprintf(hi, sizeof hi, TR("No messages yet. Say hi to %s!"), c->name);
    sk_text(S.msg_job ? TR("Loading…") : hi, tx + tw / 2, ty + th / 2 + 6, 9.5f, CH_DIM, 1, tw - 10);
  }
  for (int i = 0; i < S.nm; i++) {
    Message *m = &S.msgs[i];
    bool mine = m->sender == W.guest_id;
    int day = day_key(m->created);
    if (day != prev_day) {
      char label[32]; day_label(m->created, label, sizeof label);
      float lw = text_width(label, 8) + 12;
      if (y + 14 > ty && y < ty + th) { fill_round(tx + (tw - lw) / 2 - 1, y - 1, lw + 2, 14, 6, sk_rgb(CH_INK)); fill_round(tx + (tw - lw) / 2, y, lw, 12, 5, sk_rgb(CH_YEL)); text_draw(label, tx + tw / 2, y + 1, 8, sk_rgb(CH_INK), 1); }
      y += 18;
    }
    bool start = i == 0 || day != prev_day || S.msgs[i - 1].sender != m->sender || m->created - S.msgs[i - 1].created > 300;
    if (start && i) y += 3;
    prev_day = day;
    if (!m->lines) m->lines = sk_measure(m->text, maxw - 12, size, 60, &m->widest);
    float bw = fminf(maxw, m->widest + 12), bh = m->lines * line + 6;
    float bx = mine ? tx + tw - 8 - bw : tx + 30;
    if (y + bh > ty && y < ty + th) { bubble(bx, y, bw, bh, mine); sk_paragraph(m->text, bx + 6, y + 3, maxw - 11, size, CH_INK, 60); }
    y += bh;
    bool end = i == S.nm - 1 || S.msgs[i + 1].sender != m->sender || S.msgs[i + 1].created - m->created > 300 || day_key(S.msgs[i + 1].created) != day;
    if (end) {
      if (!mine && y - 10 > ty && y - 30 < ty + th) sk_head(c->look, tx + 15, y - 10);
      char hm[16]; when(m->created, true, hm, sizeof hm);
      if (y + 11 > ty && y < ty + th) sk_text(hm, mine ? bx + bw : bx + 2, y + 1, 7.5f, CH_DIM, mine ? 2 : 0, 60);
      y += 11;
    } else y += 2;
  }
  S.content = y + S.scroll - ty + 4;
  sk_clip_off();
  if (S.content > th) {
    float track = th - 4, thumb = fmaxf(14, track * th / S.content), at = max > 0 ? S.scroll / max : 0;
    fill_round(tx + tw - 4, ty + 2, 3, track, 1, sk_rgba(0x000000, 30));
    fill_round(tx + tw - 4, ty + 2 + (track - thumb) * at, 3, thumb, 1, sk_rgba(CH_INK, 150));
  }
  // Composer: tap the field, Send or A to write (the system keyboard).
  float by = IN_Y + IN_H - 23;
  fill_rect(x, by - 2, w, 2, sk_rgb(CH_YEL));
  fill_round(x + 3, by + 1, w - 70, 19, 9, sk_rgb(CH_INK));
  fill_round(x + 4, by + 2, w - 72, 17, 8, sk_rgb(SK_WHITE));
  char hint[64]; snprintf(hint, sizeof hint, TR("Message %s…"), c->name);
  sk_text(hint, x + 12, by + 5, 9.5f, 0x9a9a9a, 0, w - 90);
  bool field = sk_hit(x + 3, by + 1, w - 70, 19);
  fill_round(x + w - 63, by + 1, 60, 19, 9, sk_rgb(CH_INK));
  fill_round(x + w - 62, by + 2, 58, 17, 8, sk_rgb(S.act_job ? 0xe8d48a : CH_YEL));
  text_draw(TR("Send"), x + w - 33, by + 4, 10, sk_rgb(CH_INK), 1);
  bool send = sk_hit(x + w - 63, by + 1, 60, 19);
  if (!S.act_job && (field || send || K.a)) { S.stick = true; open_writer(); }
  static u64 refreshed;
  if (now - refreshed > 3000) { refreshed = now; load_messages(); }
}

bool friends_back(void) { if (!S.peer) return false; S.peer = 0; S.menu = false; return true; }

static void mission_done(const char *text,void *ctx) {
  (void)ctx;if(S.act_job)return;
  json_t *j=json_pack("{s:s,s:i,s:s}","action","mission","peer",0,"text",text);
  char *body=j?json_dumps(j,JSON_COMPACT):NULL;json_decref(j);
  S.act_job=body?net_http("POST","/api/social",body,true):0;free(body);
  if(!S.act_job)ui_toast(TR("Could not save the mission."),now_ms());
}
void friends_draw(u64 now) {
  if (sk_window(WIN_X, WIN_Y, WIN_W, WIN_H, TR("Friends Console"))) { ui_close(); return; }
  sk_content(IN_X, IN_Y, IN_W, IN_H);
  if (!net_online()) {
    sk_paragraph(net_state() == NET_OFFLINE ? TR("The Friends Console works online. Open Help to connect to tweebbo.lol.")
                                             : TR("Connecting to the hotel…"),
                 IN_X + 8, IN_Y + 10, IN_W - 16, 11, SK_TEXT, 4);
    return;
  }
  if (S.peer) { conversation(now); return; }
  char tabs[4][32];
  snprintf(tabs[0], sizeof tabs[0], TR("Friends (%d)"), S.nf);
  snprintf(tabs[1], sizeof tabs[1], S.ni ? TR("Requests (%d)") : TR("Requests"), S.ni);
  snprintf(tabs[2], sizeof tabs[2],"%s",TR("Search"));
  snprintf(tabs[3],sizeof tabs[3],"%s",TR("My info"));
  float tw = (IN_W - 10) / 4;
  for (int i = 0; i < 4; i++)
    if (sk_tab(IN_X + 2 + i * (tw + 2), IN_Y + 2, tw, 16, tabs[i], S.view == i)) { S.view = i; S.list.scroll = 0; S.list.focus = -1; }
  if (K.left || K.right) { S.view = (S.view + (K.right ? 1 : 3)) % 4; S.list.focus = -1; }
  float ly = IN_Y + 22, lh = IN_H - 24;
  if(S.view==3) {
    sk_text(W.name,IN_X+8,ly+6,11,SK_TEXT,0,IN_W-16);
    sk_text(TR("Mission"),IN_X+8,ly+27,10,SK_DIM,0,IN_W-16);
    sk_paragraph(S.mission,IN_X+8,ly+45,IN_W-16,11,SK_TEXT,4);
    if(sk_button(IN_X+8,IN_Y+IN_H-27,IN_W-16,TR("Edit mission (A)"),!S.act_job) || (K.a&&!S.act_job))osk_open(TR("Mission (up to 50 characters)"),S.mission,50,mission_done,NULL);
    return;
  }
  const float row = S.view == 0 ? 30 : 24;
  if (S.view == 2) {
    if (sk_field(IN_X + 4, ly, IN_W - 72, S.query, TR("Player name")) || sk_button(IN_X + IN_W - 64, ly, 60, TR("Search"), true) || K.x) {
      osk_open(TR("Search for a player"), S.query, 40, search_done, NULL);
    }
    ly += 22; lh -= 22;
  }
  // Rows for the current view.
  Contact *list = S.view == 0 ? S.friends : S.view == 1 ? S.incoming : S.results;
  int n = S.view == 0 ? S.nf : S.view == 1 ? S.ni + S.no : S.nr;
  fill_rect(IN_X + 2, ly, IN_W - 4, lh, sk_rgb(SK_WHITE));
  if (K.up) S.list.focus = S.list.focus <= 0 ? 0 : S.list.focus - 1;
  if (K.dn) S.list.focus = S.list.focus + 1 >= n ? n - 1 : S.list.focus + 1;
  int first = sk_list_begin(&S.list, IN_X + 2, ly, IN_W - 4, lh, n, row);
  for (int i = first; i < n; i++) {
    float y = sk_list_row_y(i);
    if (y > ly + lh) break;
    bool outgoing = S.view == 1 && i >= S.ni;
    Contact *c = outgoing ? &S.outgoing[i - S.ni] : &list[i];
    bool focus = S.list.focus == i;
    if (S.view == 0) {
      // Chat list: face with presence, name, time, newest line and unread count; the row opens the chat.
      fill_rect(IN_X + 2, y, IN_W - 4, row - 1, sk_rgb(focus ? 0xffe680 : c->unread ? 0xfff6cc : SK_WHITE));
      fill_rect(IN_X + 6, y + row - 1, IN_W - 12, 1, sk_rgb(CH_LINE));
      C2D_DrawCircleSolid(IN_X + 16, y + 15, 0.5f, 12, sk_rgb(CH_INK));
      C2D_DrawCircleSolid(IN_X + 16, y + 15, 0.5f, 11, sk_rgb(0xffe680));
      sk_head(c->look, IN_X + 16, y + 14);
      C2D_DrawCircleSolid(IN_X + 25, y + 24, 0.5f, 4, sk_rgb(SK_WHITE));
      C2D_DrawCircleSolid(IN_X + 25, y + 24, 0.5f, 3, sk_rgb(c->room[0] ? 0x58c322 : 0x9e9e9e));
      char at[16] = "";
      if (c->last_at) when(c->last_at, false, at, sizeof at);
      float right = IN_X + IN_W - 8;
      if (at[0]) sk_text(at, right, y + 3, 8.5f, c->unread ? CH_INK : CH_DIM, 2, 60);
      sk_text(c->name, IN_X + 36, y + 2, 10.5f, CH_INK, 0, IN_W - 104);
      char preview[128];
      if (c->last[0]) snprintf(preview, sizeof preview, c->last_mine ? TR("You: %s") : "%s", c->last);
      else snprintf(preview, sizeof preview, "%s", c->room[0] ? TR("Online") : TR("Say hi!"));
      sk_text(preview, IN_X + 36, y + 16, 8.5f, c->unread ? CH_INK : CH_DIM, 0, IN_W - (c->unread ? 74 : 52));
      if (c->unread) {
        char u[8]; snprintf(u, sizeof u, c->unread > 99 ? "99+" : "%d", c->unread);
        float uw = fmaxf(16, text_width(u, 8.5f) + 8);
        fill_round(right - uw, y + 15, uw, 12, 6, sk_rgb(CH_INK));
        text_draw(u, right - uw / 2, y + 15, 8.5f, sk_rgb(CH_YEL), 1);
      }
      if (sk_list_row_clicked(i) || (focus && K.a)) { S.peer = c->id; S.nm = 0; S.scroll = 0; S.content = 0; S.stick = true; S.menu = false; load_messages(); }
      continue;
    }
    fill_rect(IN_X + 2, y, IN_W - 4, row - 1, sk_rgb(focus ? SK_SELECT : i % 2 ? SK_ROW_ALT : SK_ROW));
    sk_head(c->look, IN_X + 14, y + 12);
    sk_text(c->name, IN_X + 28, y + 2, 10.5f, SK_TEXT, 0, 120);
    float bx = IN_X + IN_W - 6;
    if (S.view == 1 && !outgoing) {
      sk_text(TR("wants to be your friend"), IN_X + 28, y + 13, 8.5f, SK_DIM, 0, 120);
      if (sk_go(bx - 52, y + 3, 50, 17, TR("Accept"), true) || (focus && K.a)) friends_act("accept", c->id, "");
      if (sk_button(bx - 110, y + 3, 54, TR("Decline"), true)) friends_act("reject", c->id, "");
    } else if (outgoing) {
      sk_text(TR("request sent"), IN_X + 28, y + 13, 8.5f, SK_DIM, 0, 120);
      if (sk_button(bx - 60, y + 3, 58, TR("Cancel"), true)) friends_act("cancel", c->id, "");
    } else {
      bool friend_ = find(S.friends, S.nf, c->id) != NULL, pending = find(S.outgoing, S.no, c->id) != NULL;
      if (c->id == W.guest_id) sk_text(TR("You"), bx - 4, y + 6, 9.5f, SK_DIM, 2, 60);
      else if (friend_) sk_text(TR("Friend"), bx - 4, y + 6, 9.5f, SK_DIM, 2, 60);
      else if (pending) sk_text(TR("Request sent"), bx - 4, y + 6, 9.5f, SK_DIM, 2, 80);
      else if (sk_go(bx - 74, y + 3, 72, 17, TR("Add friend"), true) || (focus && K.a)) friends_act("request", c->id, "");
    }
  }
  sk_list_end();
  if (!n) {
    const char *empty = S.view == 0 ? (S.loaded ? "No friends yet. Select someone in a room to add them." : "Loading…")
                      : S.view == 1 ? "No friend requests." : S.status[0] ? S.status : "Search for players by name.";
    sk_paragraph(empty, IN_X + 10, ly + 14, IN_W - 20, 10.5f, SK_DIM, 3);
  }
}
