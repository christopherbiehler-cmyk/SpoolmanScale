#include "archived_tag_popup.h"

#include <lvgl.h>
#include <stdio.h>
#include <string.h>

#include "app/app_state.h"
#include "lang.h"
#include "spool_flow.h"
#include "ui/theme.h"
#include "ui/ui_common.h"
#include "ui/unknown_spool_popup.h"
#include "ui/weight_popup.h"

// Draft: screen pending approval (niko_fragen.md F3). Built on the same scrim
// and box as showConfirmPopup().

static lv_obj_t* s_popup = nullptr;
static char s_uid[40] = "";
static bool s_is_bambu = false;

void closeArchivedTagDialog() {
  if (s_popup) { lv_obj_del_async(s_popup); s_popup = nullptr; }
}

void showArchivedTagDialog(const char* uid, bool is_bambu, const char* date) {
  closeArchivedTagDialog();
  snprintf(s_uid, sizeof(s_uid), "%s", uid ? uid : "");
  s_is_bambu = is_bambu;

  lv_obj_t* popup = lv_obj_create(lv_scr_act());
  s_popup = popup;
  lv_obj_set_size(popup, 480, 320);
  lv_obj_set_pos(popup, 0, 0);
  lv_obj_set_style_bg_color(popup, lv_color_hex(UI_COL_SCRIM), 0);
  lv_obj_set_style_bg_opa(popup, UI_OPA_SCRIM, 0);
  lv_obj_set_style_border_width(popup, 0, 0);
  lv_obj_set_style_radius(popup, 0, 0);
  lv_obj_set_style_pad_all(popup, 0, 0);
  lv_obj_clear_flag(popup, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t* box = lv_obj_create(popup);
  lv_obj_set_style_bg_color(box, lv_color_hex(UI_COL_SURFACE), 0);
  lv_obj_set_style_border_color(box, lv_color_hex(UI_COL_POPUP_BORDER), 0);
  lv_obj_set_style_border_width(box, 2, 0);
  lv_obj_set_style_radius(box, 12, 0);
  lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

  const int BOX_W = 400;
  const int BTN_H = 56;
  const int BOX_H = 220;
  lv_obj_set_size(box, BOX_W, BOX_H);
  lv_obj_align(box, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_pad_all(box, 0, 0);

  char msg[128];
  snprintf(msg, sizeof(msg), T(STR_ARCH_TAG_MSG), sm_id, date[0] ? date : "-");
  lv_obj_t* lbl = lv_label_create(box);
  lv_label_set_text(lbl, msg);
  lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_INK), 0);
  lv_obj_set_style_text_font(lbl, &lv_font_montserrat_ext_20, 0);
  lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(lbl, BOX_W - 40);
  lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 44);

  const int BTN_Y = BOX_H - BTN_H - 18;

  // Primary: bring the archived spool back at the weight the user weighs next.
  lv_obj_t* btn_restore = lv_btn_create(box);
  lv_obj_set_size(btn_restore, 180, BTN_H);
  lv_obj_set_pos(btn_restore, 12, BTN_Y);
  lv_obj_set_style_radius(btn_restore, 8, 0);
  lv_obj_add_event_cb(btn_restore, [](lv_event_t* e) {
    closeArchivedTagDialog();
    showWeightPopup();
  }, LV_EVENT_CLICKED, NULL);
  lv_obj_t* lbl_restore = lv_label_create(btn_restore);
  lv_label_set_text(lbl_restore, T(STR_ARCH_TAG_RESTORE));
  lv_obj_set_style_text_font(lbl_restore, &lv_font_montserrat_ext_18, 0);
  lv_obj_center(lbl_restore);
  uiBtnRole(btn_restore, BTN_CONFIRM);

  // Alternative: leave the archived spool alone and offer a new spool instead.
  lv_obj_t* btn_new = lv_btn_create(box);
  lv_obj_set_size(btn_new, 180, BTN_H);
  lv_obj_set_pos(btn_new, 208, BTN_Y);
  lv_obj_set_style_radius(btn_new, 8, 0);
  lv_obj_set_style_shadow_width(btn_new, 0, 0);
  lv_obj_add_event_cb(btn_new, [](lv_event_t* e) {
    const char* uid = s_uid;
    const bool is_bambu = s_is_bambu;
    closeArchivedTagDialog();
    // Forget the archived match so the offer card stays open: it lives only
    // while no spool is found (stillUnknown in unknown_spool_popup.cpp), and
    // the link uid has to name the tag it would link (lookupFollowUp does the
    // same for a tag that came up empty).
    sm_found = false;
    sm_archived = false;
    strncpy(link_tag_uid, uid, sizeof(link_tag_uid) - 1);
    link_tag_uid[sizeof(link_tag_uid) - 1] = '\0';
    unknownSpoolOffer(is_bambu, uid);
  }, LV_EVENT_CLICKED, NULL);
  lv_obj_t* lbl_new = lv_label_create(btn_new);
  lv_label_set_text(lbl_new, T(STR_ARCH_TAG_NEW));
  lv_obj_set_style_text_font(lbl_new, &lv_font_montserrat_ext_18, 0);
  lv_obj_center(lbl_new);
  styleLeaveButton(btn_new);
}
