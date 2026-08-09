/*
 * nec_ir.cpp — Interrupt-driven NEC IR decoder for STM32duino (Arduino)
 *
 * Replaces both IRremote and the HAL/DMA approach, both of which conflict
 * with STM32duino internal resources.
 *
 * Method: attachInterrupt(CHANGE) on IR_RECEIVE_PIN (PB10).
 *   The ISR timestamps every edge with micros() and runs a state machine
 *   that measures mark/space durations to decode NEC frames in real time.
 *   Zero CPU cost between button presses. No HAL timer conflicts.
 *
 * NEC timing (nominal):
 *   AGC leader   : 9000 µs LOW  + 4500 µs HIGH  → full frame follows
 *   Repeat leader: 9000 µs LOW  + 2250 µs HIGH  → repeat
 *   Bit "0"      :  562 µs LOW  +  562 µs HIGH
 *   Bit "1"      :  562 µs LOW  + 1687 µs HIGH
 */

#include "nec_ir.h"
#include "ui_manager.h"
#include "global.h"
#include "jl_uart.h"
#include "eprom.h"
#include "lcd.h"

// ─── Timing windows (µs) ─────────────────────────────────────────────────────
#define NEC_AGC_MARK_MIN     8000u
#define NEC_AGC_MARK_MAX    10000u
#define NEC_AGC_SPACE_MIN    3500u   // full frame
#define NEC_AGC_SPACE_MAX    5500u
#define NEC_RPT_SPACE_MIN    1800u   // repeat frame
#define NEC_RPT_SPACE_MAX    3200u
#define NEC_BIT_MARK_MIN      300u
#define NEC_BIT_MARK_MAX      800u
#define NEC_ONE_SPACE_MIN    1200u
#define NEC_ONE_SPACE_MAX    2200u
#define NEC_ZERO_SPACE_MIN    300u
#define NEC_ZERO_SPACE_MAX    900u
#define NEC_TIMEOUT_US       15000u  // reset state machine after this gap

// ─── ISR state machine ────────────────────────────────────────────────────────
enum NecState : uint8_t {
    NEC_IDLE,
    NEC_AGC_MARK,
    NEC_AGC_SPACE,
    NEC_DATA_MARK,
    NEC_DATA_SPACE
};

static volatile NecState necState   = NEC_IDLE;
static volatile uint32_t lastEdgeUs = 0;
static volatile uint32_t rawCode    = 0;
static volatile uint8_t  bitCount   = 0;

// Results consumed by ir_task()
static volatile bool     codeReady   = false;
static volatile bool     repeatReady = false;
static volatile uint32_t lastCode    = 0;

// ─── ISR — fires on every edge (CHANGE) ──────────────────────────────────────
static void nec_isr(void) {
    uint32_t now      = micros();
    uint32_t duration = now - lastEdgeUs;
    lastEdgeUs        = now;

    bool pinHigh = digitalRead(IR_RECEIVE_PIN);  // level AFTER the edge

    switch (necState) {

        // Waiting for start of AGC burst (falling edge, pin → LOW)
        case NEC_IDLE:
            if (!pinHigh) necState = NEC_AGC_MARK;
            break;

        // Measuring AGC burst LOW duration (next edge will be rising)
        case NEC_AGC_MARK:
            if (pinHigh) {
                if (duration >= NEC_AGC_MARK_MIN && duration <= NEC_AGC_MARK_MAX)
                    necState = NEC_AGC_SPACE;
                else
                    necState = NEC_IDLE;
            } else {
                necState = NEC_IDLE;  // spurious falling edge
            }
            break;

        // Measuring AGC space HIGH duration (next edge will be falling)
        case NEC_AGC_SPACE:
            if (!pinHigh) {
                if (duration >= NEC_AGC_SPACE_MIN && duration <= NEC_AGC_SPACE_MAX) {
                    rawCode  = 0;
                    bitCount = 0;
                    necState = NEC_DATA_MARK;
                } else if (duration >= NEC_RPT_SPACE_MIN && duration <= NEC_RPT_SPACE_MAX) {
                    repeatReady = true;
                    necState    = NEC_IDLE;
                } else {
                    necState = NEC_IDLE;
                }
            } else {
                necState = NEC_IDLE;
            }
            break;

        // Measuring bit-mark LOW duration
        case NEC_DATA_MARK:
            if (pinHigh) {
                if (duration >= NEC_BIT_MARK_MIN && duration <= NEC_BIT_MARK_MAX)
                    necState = NEC_DATA_SPACE;
                else
                    necState = NEC_IDLE;
            } else {
                necState = NEC_IDLE;
            }
            break;

        // Measuring bit-space HIGH duration → determine bit value
        case NEC_DATA_SPACE:
            if (!pinHigh) {
                if (duration >= NEC_ONE_SPACE_MIN && duration <= NEC_ONE_SPACE_MAX) {
                    rawCode |= (1UL << bitCount);   // bit "1"
                    bitCount++;
                } else if (duration >= NEC_ZERO_SPACE_MIN && duration <= NEC_ZERO_SPACE_MAX) {
                    bitCount++;                     // bit "0" (rawCode bit already 0)
                } else {
                    necState = NEC_IDLE;
                    break;
                }

                if (bitCount == 32) {
                    // Full frame — validate NEC checksum
                    uint8_t addr    = (rawCode >>  0) & 0xFF;
                    uint8_t addrInv = (rawCode >>  8) & 0xFF;
                    uint8_t cmd     = (rawCode >> 16) & 0xFF;
                    uint8_t cmdInv  = (rawCode >> 24) & 0xFF;

                    // Standard NEC: addr ^ addrInv == 0xFF  AND  cmd ^ cmdInv == 0xFF
                    // Extended NEC: only cmd pair is verified (allow 16-bit address)
                    if ((cmd ^ cmdInv) == 0xFF) {
                        if ((addr ^ addrInv) == 0xFF || true) { // accept both variants
                            lastCode  = rawCode;
                            codeReady = true;
                        }
                    }
                    necState = NEC_IDLE;
                } else {
                    necState = NEC_DATA_MARK;
                }
            } else {
                necState = NEC_IDLE;
            }
            break;

        default:
            necState = NEC_IDLE;
            break;
    }
}

// ─── Timeout watchdog (called from ir_task) ───────────────────────────────────
static void nec_timeout_check(void) {
    if (necState != NEC_IDLE) {
        noInterrupts();
        uint32_t last = lastEdgeUs;
        interrupts();
        if ((micros() - last) > NEC_TIMEOUT_US) {
            noInterrupts();
            necState = NEC_IDLE;
            interrupts();
        }
    }
}

// ─── Key translation: raw 32-bit NEC → 16-bit key used by handleKeyAction ────
// Format matches all defines in nec_ir.h: key = ((~cmd & 0xFF) << 8) | cmd
static inline uint16_t raw_to_key(uint32_t raw) {
    uint8_t cmd = (raw >> 16) & 0xFF;
    return (uint16_t)(((~cmd & 0xFF) << 8) | cmd);
}

// ─────────────────────────────────────────────────────────────────────────────
//  IR SEND — software bit-bang (unchanged from original)
// ─────────────────────────────────────────────────────────────────────────────
void send_nec_raw(uint32_t cde) {
    if (audio.audio_module == 0) return;

    // Leader
    digitalWrite(IR_SEND_PIN, LOW);
    delayMicroseconds(9000);
    digitalWrite(IR_SEND_PIN, HIGH);
    delayMicroseconds(4500);

    // 32 bits LSB first
    for (uint8_t i = 0; i < 32; i++) {
        digitalWrite(IR_SEND_PIN, LOW);
        delayMicroseconds(562);
        digitalWrite(IR_SEND_PIN, HIGH);
        delayMicroseconds((cde & 0x01) ? 1685 : 562);
        cde >>= 1;
    }

    // Stop bit
    digitalWrite(IR_SEND_PIN, LOW);
    delayMicroseconds(562);
    digitalWrite(IR_SEND_PIN, HIGH);

    delay(40);
}

// ─────────────────────────────────────────────────────────────────────────────
//  handleKeyAction — unchanged logic from original
// ─────────────────────────────────────────────────────────────────────────────
void handleKeyAction(uint16_t key) {
    DEBUG_PRINTF("IR Key: 0x%04X\n", key);

    if (current_menu == SETUP_SELECTION_MENU) {
        if (key == CH_PLUS) {
            setup_menu_index = (setup_menu_index + 1) % 3;
            update_ui = 1;
        } else if (key == CH_MINU) {
            setup_menu_index = (setup_menu_index + 2) % 3;
            update_ui = 1;
        } else if (key == PLAY_PAUS) {
            if (setup_menu_index == 0) {
                current_menu = GAIN_MENU;
                control_menu = GAIN;
                display_msg.line1 = "Gain Setting";
                display_msg.c1 = 1;
            } else if (setup_menu_index == 1) {
                current_menu = NAME_EDITOR_MENU;
                name_cursor_pos = 0;
                lcd_clr();
                lcd_csr(2, 0);
                lcd_print("Name Editor");
                delay(1000);
            } else if (setup_menu_index == 2) {
                current_menu = AUDIO_MODULE_MENU;
            }
            display_timer_enable = 0;
            update_ui = 1;
        } else if (key == DIS_P) {
            current_menu = HOME_MENU;
            clr_display = 1;
            update_ui = 1;
        }
        return;
    }

    if (current_menu == AUDIO_MODULE_MENU) {
        if (key == CH_PLUS || key == CH_MINU) {
            audio.audio_module = (audio.audio_module == 0) ? 1 : 0;
            update_ui = 1;
        } else if (key == SAVE_R) {
            if (audio.audio_module == 1 && (audio.input == BT_IN || audio.input == FM_IN)) {
                audio.input = USB_IN;
                update_audio = 1;
                eprom_w(EP_INPUT, audio.input);
            }
            update_ep = EP_AUDIO_MOD;
            current_menu = SETUP_SELECTION_MENU;
            update_ui = 1;
        } else if (key == DIS_P) {
            audio.audio_module = eprom_r(EP_AUDIO_MOD);
            current_menu = SETUP_SELECTION_MENU;
            update_ui = 1;
        }
        return;
    }

    if (current_menu == NAME_EDITOR_MENU) {
        static uint16_t last_t9_key    = 0;
        static uint8_t  t9_press_count = 0;
        static uint32_t last_t9_time   = 0;

        const char* t9_chars[] = {
            " 0-",        // 0
            ".,?!1",      // 1
            "ABCabc2",    // 2
            "DEFdef3",    // 3
            "GHIghi4",    // 4
            "JKLjkl5",    // 5
            "MNOmno6",    // 6
            "PQRSpqrs7",  // 7
            "TUVtuv8",    // 8
            "WXYZwxyz9"   // 9
        };

        int key_idx = -1;
        switch (key) {
            case ZERO:  key_idx = 0; break;
            case ONE:   key_idx = 1; break;
            case TWO:   key_idx = 2; break;
            case THREE: key_idx = 3; break;
            case FOUR:  key_idx = 4; break;
            case FIVE:  key_idx = 5; break;
            case SIX:   key_idx = 6; break;
            case SEVEN: key_idx = 7; break;
            case EIGHT: key_idx = 8; break;
            case NINE:  key_idx = 9; break;
        }

        if (key_idx >= 0) {
            if (key == last_t9_key && (millis() - last_t9_time < 1500)) {
                t9_press_count++;
            } else {
                if (last_t9_key != 0 && (millis() - last_t9_time < 1500)) {
                    if (name_cursor_pos < 15) name_cursor_pos++;
                }
                last_t9_key    = key;
                t9_press_count = 0;
            }
            last_t9_time = millis();

            int len = 0;
            while (t9_chars[key_idx][len]) len++;
            brand_name[name_cursor_pos] = t9_chars[key_idx][t9_press_count % len];
            update_ui = 1;
            return;
        }

        if (key == CH_MINU) {
            if (name_cursor_pos > 0) name_cursor_pos--;
            last_t9_key = 0; update_ui = 1;
        } else if (key == CH_PLUS) {
            if (name_cursor_pos < 15) name_cursor_pos++;
            last_t9_key = 0; update_ui = 1;
        } else if (key == SLEEP_MIN) {
            brand_name[name_cursor_pos] = ' ';
            if (name_cursor_pos > 0) name_cursor_pos--;
            last_t9_key = 0; update_ui = 1;
        } else if (key == PLAY_PAUS) {
            brand_name[name_cursor_pos] = ' ';
            if (name_cursor_pos < 15) name_cursor_pos++;
            last_t9_key = 0; update_ui = 1;
        } else if (key == VOL_PLUS) {
            for (int i = 15; i > 0; i--) brand_name[i] = brand_name[i - 1];
            brand_name[0] = ' ';
            if (name_cursor_pos < 15) name_cursor_pos++;
            last_t9_key = 0; update_ui = 1;
        } else if (key == VOL_MINU) {
            for (int i = 0; i < 15; i++) brand_name[i] = brand_name[i + 1];
            brand_name[15] = ' ';
            if (name_cursor_pos > 0) name_cursor_pos--;
            last_t9_key = 0; update_ui = 1;
        } else if (key == SAVE_R) {
            eprom_save_name();
            current_menu = SETUP_SELECTION_MENU;
            lcd.noBlink();
            update_ui = 1; last_t9_key = 0;
        } else if (key == DIS_P) {
            eprom_load();
            current_menu = SETUP_SELECTION_MENU;
            lcd.noBlink();
            update_ui = 1; last_t9_key = 0;
        }
        return;
    }

    switch (key) {
        case VOL_PLUS:
            send_nec_raw(IR_EMIT_VOL_PLUS);
            if (current_menu == HOME_MENU) control_menu = MASTER;
            if (current_menu == GAIN_MENU) control_menu = GAIN;
            control_forward();
            break;
        case VOL_MINU:
            send_nec_raw(IR_EMIT_VOL_MINUS);
            if (current_menu == HOME_MENU) control_menu = MASTER;
            if (current_menu == GAIN_MENU) control_menu = GAIN;
            control_backward();
            break;
        case SL_PLUS:  control_menu = FRONT;  control_forward();   break;
        case SL_MINU:  control_menu = FRONT;  control_backward();  break;
        case SR_PLUS:  control_menu = REAR;   control_forward();   break;
        case SR_MINU:  control_menu = REAR;   control_backward();  break;
        case CEN_PLUS: control_menu = CENTER; control_forward();   break;
        case CEN_MINU: control_menu = CENTER; control_backward();  break;
        case SW_PLUS:  control_menu = SUB;    control_forward();   break;
        case SW_MINU:  control_menu = SUB;    control_backward();  break;
        case FL_PLUS:  control_menu = BASS;   control_forward();   break;
        case FL_MINU:  control_menu = BASS;   control_backward();  break;
        case FR_PLUS:  control_menu = TREB;   control_forward();   break;
        case FR_MINU:  control_menu = TREB;   control_backward();  break;

        case CH_PLUS:
            send_nec_raw(IR_EMIT_FWD);
            if (audio.input == USB_IN || audio.input == BT_IN || audio.input == FM_IN) {
                jl_send_cmd("NXT\n");
                if (audio.input == FM_IN) last_ui_interaction -= 2000;
            }
            break;
        case CH_MINU:
            send_nec_raw(IR_EMIT_BACKW);
            if (audio.input == USB_IN || audio.input == BT_IN || audio.input == FM_IN) {
                jl_send_cmd("PRV\n");
                if (audio.input == FM_IN) last_ui_interaction -= 2000;
            }
            break;
        case PLAY_PAUS:
            send_nec_raw(IR_EMIT_PLAY_PAUSE);
            if (audio.input == USB_IN || audio.input == BT_IN || audio.input == FM_IN) {
                if (jl_is_playing) { jl_send_cmd("PAU\n"); jl_is_playing = false; }
                else               { jl_send_cmd("PLY\n"); jl_is_playing = true;  }
                if (audio.input == FM_IN) last_ui_interaction -= 2000;
            }
            break;

        case USB:
            send_nec_raw(IR_EMIT_MODE);
            audio.input = USB_IN;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;
        case AUTO:
            if (audio.audio_module == 1) break;
            audio.input = BT_IN;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;
        case SD_FM:
            if (audio.audio_module == 1) break;
            audio.input = FM_IN;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;
        case AUX:
            audio.input = AUX_IN;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;
        case DVD:
            audio.input = IN_5_1;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;
        case EQ_M:
            send_nec_raw(IR_EMIT_EQ);
            audio.input = ARC_IN;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;
        case EQ_P:
            send_nec_raw(IR_EMIT_EQ);
            audio.input = OPT_IN;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;
        case DIS_M:
            audio.input = COAX_IN;
            update_ui = 1; update_audio = 1; update_ep = EP_INPUT;
            break;

        case ZERO:  send_nec_raw(IR_EMIT_0); append_code('0'); break;
        case ONE:   send_nec_raw(IR_EMIT_1); append_code('1'); break;
        case TWO:   send_nec_raw(IR_EMIT_2); append_code('2'); break;
        case THREE: send_nec_raw(IR_EMIT_3); append_code('3'); break;
        case FOUR:  send_nec_raw(IR_EMIT_4); append_code('4'); break;
        case FIVE:  send_nec_raw(IR_EMIT_5); append_code('5'); break;
        case SIX:   send_nec_raw(IR_EMIT_6); append_code('6'); break;
        case SEVEN: send_nec_raw(IR_EMIT_7); append_code('7'); break;
        case EIGHT: send_nec_raw(IR_EMIT_8); append_code('8'); break;
        case NINE:  send_nec_raw(IR_EMIT_9); append_code('9'); break;

        case DIS_P:
            if (current_menu == GAIN_MENU) {
                audio.gain = eprom_r(EP_GAIN);
                current_menu = SETUP_SELECTION_MENU;
                control_menu = MASTER;
                update_ui = 1;
            }
            break;
        case SAVE_R:
            if (control_menu == GAIN) {
                display_msg.line1 = "Saving...";
                update_ep = EP_GAIN;
                current_menu = SETUP_SELECTION_MENU;
                control_menu = MASTER;
                update_ui = 1;
            }
            break;
        case MUTE:
            send_nec_raw(IR_EMIT_MUTE);
            update_ui = 1;
            if (current_menu == STANDBY_MENU) break;
            if (current_menu != MUTE_MENU) {
                current_menu = MUTE_MENU;
                update_audio = 1;
            } else {
                current_menu = HOME_MENU;
                update_audio = 1;
                clr_display  = 1;
            }
            break;
        case PRO:
            if (audio.prologic_mode == 1) {
                audio.prologic_mode = 2;
                display_msg.line1 = "PROLOGIC MODE 2";
            } else {
                audio.prologic_mode = 1;
                display_msg.line1 = "PROLOGIC MODE 1";
            }
            display_msg.c1 = 0;
            update_ui = 1; update_audio = 1; update_ep = EP_PROLOGIC;
            break;
        case POWER:
            update_ui = 1; update_audio = 1;
            if (current_menu != STANDBY_MENU) {
                current_menu = STANDBY_MENU;
                jl_send_cmd("STB\n");
            } else {
                current_menu = HOME_MENU;
                control_menu = MASTER;
                update_ui = 1; update_audio = 1;
                jl_send_cmd("POW\n");
                display_msg.line1 = brand_name;
                display_msg.line2 = "";
                display_msg.c1 = 0;
                display_msg.c2 = 0;
            }
            break;
        default:
            break;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  ir_task — called from the main loop, non-blocking.
//  Dispatches decoded keys and handles NEC auto-repeat behaviour.
// ─────────────────────────────────────────────────────────────────────────────
void ir_task(void) {
    static uint16_t lastKey     = 0;
    static uint32_t pressStart  = 0;
    static uint32_t lastAction  = 0;
    static uint32_t lastReceive = 0;

    nec_timeout_check();

    uint32_t now = millis();

    // ── New full frame ────────────────────────────────────────────────────────
    if (codeReady) {
        uint32_t raw;
        noInterrupts();
        raw       = lastCode;
        codeReady = false;
        interrupts();

        uint16_t key = raw_to_key(raw);
        lastKey      = key;
        pressStart   = now;
        lastAction   = now;
        lastReceive  = now;
        last_ui_interaction = now;
        handleKeyAction(key);
        return;
    }

    // ── NEC repeat frame ──────────────────────────────────────────────────────
    if (repeatReady) {
        noInterrupts();
        repeatReady = false;
        interrupts();

        if ((now - lastReceive) > 600) {
            lastKey = 0;   // chain broken — too long since last frame
        } else if (lastKey != 0) {
            lastReceive = now;

            if (lastKey == DIS_P) {
                // Long-press DIS_P (> 2 s) → enter setup menu
                if (current_menu != SETUP_SELECTION_MENU
                    && current_menu != AUDIO_MODULE_MENU
                    && current_menu != GAIN_MENU
                    && current_menu != NAME_EDITOR_MENU
                    && (now - pressStart) > 2000) {
                    current_menu     = SETUP_SELECTION_MENU;
                    setup_menu_index = 0;
                    update_ui        = 1;
                    lastKey          = 0;
                }
            } else {
                // Standard repeat: accelerate after 400 ms, fire every 150 ms
                if ((now - pressStart) > 400 && (now - lastAction) > 150) {
                    lastAction          = now;
                    last_ui_interaction = now;
                    handleKeyAction(lastKey);
                }
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  IR_RemoteInit — replaces IrReceiver.begin()
// ─────────────────────────────────────────────────────────────────────────────
void IR_RemoteInit(void) {
    // TSOP-series receivers output active-LOW (idle HIGH).
    // Trigger on CHANGE so we can measure both mark and space durations.
    pinMode(IR_RECEIVE_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(IR_RECEIVE_PIN), nec_isr, CHANGE);

    // IR TX LED — idle HIGH (active-LOW signalling)
    pinMode(IR_SEND_PIN, OUTPUT);
    digitalWrite(IR_SEND_PIN, HIGH);
}
