#include <deque>
#include <lvgl.h>
#include "scenes/scene_sequence.h"
#include "applicationInternal/commandHandler.h"
#include "applicationInternal/scenes/sceneHandler.h"
#include "applicationInternal/hardware/hardwarePresenter.h"

struct SequenceStep {
  bool hasCommand;
  uint16_t command;
  uint32_t delayAfterMs;
  bool needsBle;
};

static std::deque<SequenceStep> sequenceQueue;
static std::deque<SequenceStep> sequenceQueueBle; // runs after all regular steps
static lv_timer_t* sequenceTimer = NULL;

// The timer polls, so that the remote's activity timestamp can be refreshed during long waits (no sleep while a sequence runs).
static const uint32_t SEQUENCE_POLL_MS = 100;
static unsigned long sequenceNextStepAt = 0;

// Non blocking BLE connection handling for steps with needsBle
static const unsigned long BLE_CONNECT_TIMEOUT_MS = 10000;
static const unsigned long BLE_SETTLE_MS = 2000; // keys sent right after connecting sometimes get lost
enum BleState { BLE_IDLE, BLE_CONNECTING, BLE_SETTLING };
static BleState bleState = BLE_IDLE;
static unsigned long bleStateUntil = 0;
static bool bleFailed = false; // connection failed, skip the remaining BLE steps

// returns true when the BLE step can be executed now; skip is set if it has to be dropped
static bool sequence_bleReady(bool& skip) {
  skip = false;
  unsigned long now = millis();
  if (bleFailed) {
    skip = true;
    return false;
  }
  switch (bleState) {
    case BLE_IDLE:
      if (keyboardBLE_isConnected()) {
        return true;
      }
      if (!keyboardBLE_startConnectionToAddress("")) {
        bleFailed = true;
        skip = true;
        return false;
      }
      bleState = BLE_CONNECTING;
      bleStateUntil = now + BLE_CONNECT_TIMEOUT_MS;
      return false;
    case BLE_CONNECTING:
      if (keyboardBLE_isConnected()) {
        bleState = BLE_SETTLING;
        bleStateUntil = now + BLE_SETTLE_MS;
      } else if ((long)(now - bleStateUntil) >= 0) {
        bleState = BLE_IDLE;
        bleFailed = true;
        skip = true;
      }
      return false;
    case BLE_SETTLING:
      if ((long)(now - bleStateUntil) >= 0) {
        bleState = BLE_IDLE;
        return true;
      }
      return false;
  }
  return false;
}

static lv_obj_t* sequenceOverlay = NULL;

// Opaque, clickable overlay on the top layer: hides all buttons and swallows all touches while a sequence runs
static void sequence_showOverlay() {
  if (sequenceOverlay != NULL) {
    return;
  }
  sequenceOverlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(sequenceOverlay, LV_PCT(100), LV_PCT(100));
  lv_obj_set_pos(sequenceOverlay, 0, 0);
  lv_obj_set_style_radius(sequenceOverlay, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(sequenceOverlay, 0, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sequenceOverlay, lv_color_black(), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(sequenceOverlay, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_clear_flag(sequenceOverlay, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(sequenceOverlay, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t* content = lv_obj_create(sequenceOverlay);
  lv_obj_remove_style_all(content);
  lv_obj_set_size(content, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_center(content);
  lv_obj_set_layout(content, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(content, 16, LV_PART_MAIN);
  lv_obj_clear_flag(content, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t* icon = lv_label_create(content);
  lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, LV_PART_MAIN);
  lv_obj_set_style_text_color(icon, lv_color_white(), LV_PART_MAIN);
  lv_label_set_text(icon, LV_SYMBOL_REFRESH);

  lv_obj_t* text = lv_label_create(content);
  lv_obj_set_style_text_color(text, lv_color_white(), LV_PART_MAIN);
  lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_label_set_text(text, "Umschalten\nbitte warten...");
}

static void sequence_hideOverlay() {
  if (sequenceOverlay != NULL) {
    lv_obj_del(sequenceOverlay);
    sequenceOverlay = NULL;
  }
}

static void sequence_timer_cb(lv_timer_t* timer) {
  setLastActivityTimestamp();
  if ((long)(millis() - sequenceNextStepAt) < 0) {
    return;
  }
  std::deque<SequenceStep>& queue = sequenceQueue.empty() ? sequenceQueueBle : sequenceQueue;
  if (queue.empty()) {
    lv_timer_del(timer);
    sequenceTimer = NULL;
    bleFailed = false;
    bleState = BLE_IDLE;
    sequence_hideOverlay();
    setLabelActiveScene();
    return;
  }
  const SequenceStep& front = queue.front();
  if (front.needsBle) {
    bool skip;
    if (!sequence_bleReady(skip)) {
      if (skip) {
        queue.pop_front();
      }
      return;
    }
  }
  SequenceStep step = front;
  queue.pop_front();
  if (step.hasCommand) {
    executeCommand(step.command);
  }
  sequenceNextStepAt = millis() + step.delayAfterMs;
}

static void sequence_ensureTimer() {
  if (sequenceTimer == NULL) {
    sequenceTimer = lv_timer_create(sequence_timer_cb, SEQUENCE_POLL_MS, NULL);
    sequence_showOverlay();
  }
}

void sequence_add(uint16_t command, uint32_t delayAfterMs) {
  sequenceQueue.push_back({true, command, delayAfterMs, false});
  sequence_ensureTimer();
}

void sequence_addBle(uint16_t command, uint32_t delayAfterMs) {
  sequenceQueueBle.push_back({true, command, delayAfterMs, true});
  sequence_ensureTimer();
}

void sequence_wait(uint32_t ms) {
  if (sequenceQueue.empty()) {
    sequenceQueue.push_back({false, 0, ms, false});
    sequence_ensureTimer();
  } else {
    sequenceQueue.back().delayAfterMs += ms;
  }
}

bool sequence_isRunning() {
  return sequenceTimer != NULL;
}
