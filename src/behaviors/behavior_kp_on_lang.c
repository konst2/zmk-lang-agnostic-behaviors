/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_kp_on_lang

#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>

#include <zmk/keymap.h>
#include <zmk/behavior.h>
#include <zmk/behavior_queue.h>
#include <zmk/language.h>
#include <zmk/keys.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/position_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

struct behavior_kp_on_lang_config {
    struct zmk_behavior_binding behavior_ru;  // клавиша для переключения на русский
    struct zmk_behavior_binding behavior_en;  // клавиша для переключения на английский
    uint8_t layer_en; // слой EN
    uint8_t layer_ru; // слой RU
    uint8_t language; // целевой язык для нажатия (слой_en - английский, слой_ru - русский)
};

/*
Пока ОС переключает язык, все события клавиш ждут в общей очереди
и уходят в том порядке, в котором их набрали.
Очередь одна на все клавиши, включая обычные &kp: иначе при быстром наборе
отпускание одной клавиши теряется (она залипает), а буква обгоняет символ.
*/
#define KEY_QUEUE_SIZE 32

// событию всё равно, какой язык включён в ОС (отпускания, модификаторы, мультимедиа)
#define ANY_LANGUAGE UINT8_MAX

struct queued_key {
    struct zmk_keycode_state_changed event;
    uint8_t language;       // язык ОС, нужный для этого события
    bool is_symbol_release; // отпускание клавиши &en / &ru
};

static struct queued_key key_queue[KEY_QUEUE_SIZE];
static uint8_t queue_start = 0;
static uint8_t queue_count = 0;

// true, пока мы сами отправляем события: их нельзя снова ставить в очередь
static bool is_sending = false;

// сколько клавиш &en / &ru нажато: язык возвращаем после отпускания последней
static uint8_t held_symbols_count = 0;

// настройки последней нажатой &en / &ru: из них берём клавиши переключения языка
static const struct behavior_kp_on_lang_config *switch_config = NULL;

// когда ОС закончит последнее переключение языка (время в мс)
static int64_t language_ready_at = 0;

static void process_key_queue(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(key_queue_work, process_key_queue);

static void switch_language_to(uint8_t language) {
    if (language == get_os_language()) {
        return;
    }

    struct zmk_behavior_binding_event event = {
        .position = 0,
        .timestamp = k_uptime_get(),
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
#endif
    };
    switch_os_language(language, switch_config->layer_en, switch_config->behavior_ru,
                       switch_config->behavior_en, event);
    language_ready_at = k_uptime_get() + KP_ON_LANG_DELAY_MS;
}

static bool is_language_ready(uint8_t language) {
    if (language == ANY_LANGUAGE) {
        return true;
    }
    return language == get_os_language() && k_uptime_get() >= language_ready_at;
}

static void send_first_queued_key(void) {
    struct queued_key key = key_queue[queue_start];
    queue_start = (queue_start + 1) % KEY_QUEUE_SIZE;
    queue_count--;

    is_sending = true;
    raise_zmk_keycode_state_changed(key.event);
    is_sending = false;

    if (key.is_symbol_release && held_symbols_count > 0) {
        held_symbols_count--;
    }
}

// Отправляет события по порядку. Если следующему нужен другой язык,
// переключает его и продолжает после паузы.
static void process_key_queue(struct k_work *work) {
    while (queue_count > 0) {
        uint8_t language = key_queue[queue_start].language;
        if (!is_language_ready(language)) {
            switch_language_to(language);
            k_work_reschedule(&key_queue_work, K_MSEC(language_ready_at - k_uptime_get()));
            return;
        }
        send_first_queued_key();
    }

    if (held_symbols_count == 0) {
        switch_language_to(get_kb_language());
    }
}

static void enqueue_key(struct queued_key key) {
    // Очередь переполнена: отправляем самое старое, не дожидаясь языка.
    // Неверный символ лучше, чем потерянное отпускание и залипшая клавиша.
    if (queue_count == KEY_QUEUE_SIZE) {
        send_first_queued_key();
    }

    bool is_waiting = queue_count > 0;
    key_queue[(queue_start + queue_count) % KEY_QUEUE_SIZE] = key;
    queue_count++;

    if (!is_waiting) {
        process_key_queue(NULL);
    }
}

static int kp_on_lang_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                             struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    switch_config = dev->config;
    held_symbols_count++;

    enqueue_key((struct queued_key){
        .event = zmk_keycode_state_changed_from_encoded(binding->param1, true, event.timestamp),
        .language = switch_config->language,
    });
    return ZMK_BEHAVIOR_OPAQUE;
}

static int kp_on_lang_keymap_binding_released(struct zmk_behavior_binding *binding,
                                              struct zmk_behavior_binding_event event) {
    enqueue_key((struct queued_key){
        .event = zmk_keycode_state_changed_from_encoded(binding->param1, false, event.timestamp),
        .language = ANY_LANGUAGE,
        .is_symbol_release = true,
    });
    return ZMK_BEHAVIOR_OPAQUE;
}

// клавиши, которыми переключается язык ОС (F17 / F18)
#define LANGUAGE_SWITCH_KEYS(n)                                                                    \
    DT_INST_PHA_BY_IDX(n, bindings, 0, param1), DT_INST_PHA_BY_IDX(n, bindings, 1, param1),

static const uint32_t language_switch_keys[] = {DT_INST_FOREACH_STATUS_OKAY(LANGUAGE_SWITCH_KEYS)};

static bool is_language_switch_key(const struct zmk_keycode_state_changed *event) {
    for (int i = 0; i < ARRAY_SIZE(language_switch_keys); i++) {
        if (language_switch_keys[i] == ZMK_HID_USAGE(event->usage_page, event->keycode)) {
            return true;
        }
    }
    return false;
}

static uint8_t language_for_regular_key(const struct zmk_keycode_state_changed *event) {
    bool is_typing_key = event->state && event->usage_page == HID_USAGE_KEY &&
                         !is_mod(event->usage_page, event->keycode);
    return is_typing_key ? get_kb_language() : ANY_LANGUAGE;
}

// Обычные клавиши (&kp, &agn, &km). Придерживаем их, если очередь не пуста
// или ОС ещё не вернулась с языка символа &en / &ru на язык клавиатуры.
static int kp_on_lang_keycode_listener(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *event = as_zmk_keycode_state_changed(eh);

    // switch_config == NULL: &en / &ru ещё не нажимали, придерживать нечего.
    // Клавиши смены языка ждать не должны: очередь ждёт именно их.
    if (event == NULL || is_sending || switch_config == NULL || is_language_switch_key(event)) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    uint8_t language = language_for_regular_key(event);
    if (queue_count == 0 && is_language_ready(language)) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    enqueue_key((struct queued_key){.event = *event, .language = language});
    return ZMK_EV_EVENT_CAPTURED;
}

ZMK_LISTENER(behavior_kp_on_lang, kp_on_lang_keycode_listener);
ZMK_SUBSCRIPTION(behavior_kp_on_lang, zmk_keycode_state_changed);

static const struct behavior_driver_api behavior_kp_on_lang_driver_api = {
    .binding_pressed = kp_on_lang_keymap_binding_pressed,
    .binding_released = kp_on_lang_keymap_binding_released};

#define KP_ON_LANG_INST(n)                                                                         \
    static const struct behavior_kp_on_lang_config behavior_kp_on_lang_config_##n = {              \
        .behavior_en = ZMK_KEYMAP_EXTRACT_BINDING(0, DT_DRV_INST(n)),                              \
        .behavior_ru = ZMK_KEYMAP_EXTRACT_BINDING(1, DT_DRV_INST(n)),                              \
        .layer_en = DT_INST_PROP(n, en_layer),                                                     \
        .layer_ru = DT_INST_PROP(n, ru_layer),                                                     \
        .language = DT_INST_PROP(n, language),                                                     \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &behavior_kp_on_lang_config_##n, APPLICATION,     \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_kp_on_lang_driver_api);

DT_INST_FOREACH_STATUS_OKAY(KP_ON_LANG_INST)
