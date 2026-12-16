#include "local_inventory_screen.h"

#include <Arduino.h>
#include <lvgl.h>
#include <stdio.h>

#include "app/app_state.h"
#include "app/deferred_actions.h"
#include "app/setup_flow.h"
#include "hardware/sd_logger.h"
#include "lang.h"
#include "navigation.h"
#include "setup_frame.h"
#include "theme.h"
#include "ui_common.h"

enum LocalPage : uint8_t { LP_INFO = 0, LP_WAIT, LP_QUESTION, LP_MESSAGE };

static LocalPage s_page = LP_INFO;
static uint32_t s_count = 0;
static int s_msg_id = 0;

#define LI_X 24
#define LI_W 432
#define LI_Y1 62
#define LI_STEP 52
#define LI_BODY_Y 118

static void backToBackend(lv_event_t *e) {
  logSD("BTN: Local inventory -> Back");
  show_backend_pending = true;
}

static void onStart(lv_event_t *e) {
  logSD("BTN: Local inventory -> Start");
  local_start_pending = true;
}

static void onAdoptYes(lv_event_t *e) {
  logSD("BTN: Local inventory -> adopt found inventory");
  local_adopt_answer = 1;
  local_adopt_pending = true;
}

static void onAdoptNo(lv_event_t *e) {
  logSD("BTN: Local inventory -> keep card untouched");
  local_adopt_answer = 0;
  local_adopt_pending = true;
}

static void addInfoLine(lv_obj_t *scr, int y, int str_id) {
  lv_obj_t *l = lv_label_create(scr);
  lv_label_set_text(l, T(str_id));
  lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_INK), 0);
  lv_obj_set_style_text_font(l, UI_FONT_BODY, 0);
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(l, LI_W);
  lv_obj_set_pos(l, LI_X, y);
}

static void buildInfoPage(lv_obj_t *scr) {
  addInfoLine(scr, LI_Y1, STR_LOCAL_INFO_1);
  addInfoLine(scr, LI_Y1 + LI_STEP, STR_LOCAL_INFO_2);
  addInfoLine(scr, LI_Y1 + 2 * LI_STEP, STR_LOCAL_INFO_3);
  (void)setupActionBar(scr, T(STR_BACK), backToBackend, T(STR_SETUP_START), onStart);
}

static void buildWaitPage(lv_obj_t *scr) {
  lv_obj_t *l = lv_label_create(scr);
  lv_label_set_text(l, T(STR_WAIT));
  lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_INK_2), 0);
  lv_obj_set_style_text_font(l, UI_FONT_TITLE, 0);
  lv_obj_center(l);
}

static void buildQuestionPage(lv_obj_t *scr) {
  char line[96];
  snprintf(line, sizeof(line), T(STR_LOCAL_FOUND), (int)s_count);
  lv_obj_t *l = lv_label_create(scr);
  lv_label_set_text(l, line);
  lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_INK), 0);
  lv_obj_set_style_text_font(l, UI_FONT_BODY, 0);
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(l, LI_W);
  lv_obj_set_pos(l, LI_X, LI_BODY_Y);
  (void)setupActionBar(scr, T(STR_AMS_TIMER_NO), onAdoptNo, T(STR_AMS_TIMER_YES), onAdoptYes);
}

static void buildMessagePage(lv_obj_t *scr) {
  lv_obj_t *l = lv_label_create(scr);
  lv_label_set_text(l, T(s_msg_id));
  lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_WARN), 0);
  lv_obj_set_style_text_font(l, UI_FONT_TITLE, 0);
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(l, LI_W);
  lv_obj_set_pos(l, LI_X, LI_BODY_Y);
  (void)setupActionBar(scr, nullptr, nullptr, T(STR_BTN_OK), backToBackend);
}

void buildLocalScreen() {
  logSD("BUILD: LocalInventoryScreen");
  releaseScreen(&scr_local);
  scr_local = buildOverlayScreen();
  setupOrSettingsHeader(scr_local, T(STR_BACKEND_LOCAL), SETUP_STEP_NONE, backToBackend);
  switch (s_page) {
    case LP_INFO:     buildInfoPage(scr_local); break;
    case LP_WAIT:     buildWaitPage(scr_local); break;
    case LP_QUESTION: buildQuestionPage(scr_local); break;
    case LP_MESSAGE:  buildMessagePage(scr_local); break;
  }
}

void showLocalInfoScreen() {
  s_page = LP_INFO;
  show_local_pending = true;
}

void showLocalWaitScreen() {
  s_page = LP_WAIT;
  show_local_pending = true;
}

void showLocalFoundScreen(uint32_t count) {
  s_page = LP_QUESTION;
  s_count = count;
  show_local_pending = true;
}

void showLocalMessageScreen(int text_id) {
  s_page = LP_MESSAGE;
  s_msg_id = text_id;
  show_local_pending = true;
}
