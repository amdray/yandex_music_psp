#include "ui/ui_screen_device_login.h"

#include <pspkernel.h>
#include <pspctrl.h>
#include <stdio.h>
#include <string.h>

#include "ui/ui_draw.h"
#include "ui/ui_common.h"
#include "services/locale.h"
#include "core/logger.h"
#include "services/token_loader.h"
#include "services/playback_reporter.h"
#include "services/ya_device_auth.h"
#include "services/ya_qr_auth.h"
#include "fonts/text.h"
#include "services/qrcodegen.h"
#include "services/net_client.h"
#include "services/net_tls.h"

// Состояние экрана (как g_dc/g_login_* в main.c psp_yandex).
static ya_device_codes s_dc;
static char s_device_id[32];
static char s_msg[128];       // текст ошибки (как g_login_msg)
static volatile int s_codes_ready = 0;
static volatile int s_result = -2;   // -2 идёт, 0 ок, -1 ошибка
static volatile int s_cancel = 0;
static volatile int s_applied = 0;
static volatile int s_tries = 0;
static volatile int s_lastrc = 0;
static volatile unsigned long long s_codes_us = 0;  // когда получены коды
static UserInfo s_user;
static SceUID s_tid = -1;
// Режим: 0 = QR через Яндекс Паспорт (по умолчанию), 1 = код (device flow).
static volatile int s_mode = 0;
// Сколько живёт QR до автообновления (сек). Magic-ссылка Паспорта живёт
// несколько минут; обновляем заранее, чтобы телефон не открыл протухшую.
#define QR_REFRESH_S 180
#define QR_POLL_S 2
#define QR_MAX_REGEN 6

// QR ссылки для телефона (альтернатива ручному вводу адреса).
// Кодируется один раз при получении кодов, рисуется из s_qr_data.
#define QR_MAX_VERSION 15
static uint8_t s_qr_tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
static uint8_t s_qr_data[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
static volatile int s_qr_size = 0;  // 0 = нет кода
static char s_qr_text[YA_QR_LINK_MAX];  // URL для QR

static void login_qr_encode(const char *text)
{
    int size;
    s_qr_size = 0;
    if (!text || !text[0]) {
        return;
    }
    if (!qrcodegen_encodeText(text, s_qr_tmp, s_qr_data,
                              qrcodegen_Ecc_MEDIUM, 1, QR_MAX_VERSION,
                              qrcodegen_Mask_AUTO, true)) {
        logLine("login: qr encode failed\n");
        logger_flush();
        return;
    }
    size = qrcodegen_getSize(s_qr_data);
    s_qr_size = size;  // публикуем только готовый код (рендер в другом потоке)
    logLine("login: qr size=%d\n", s_qr_size);
    logger_flush();
}
// QR справа: максимально крупно (модуль 2..5 px), тёмные модули строки
// склеиваются в один прямоугольник (меньше примитивов на кадр).
static float login_qr_box(int *out_scale)
{
    int size = s_qr_size;
    int scale;
    if (size <= 0) {
        *out_scale = 0;
        return 0.0f;
    }
    scale = 216 / (size + 8);
    if (scale > 5) scale = 5;
    if (scale < 2) scale = 2;
    *out_scale = scale;
    return (float)((size + 8) * scale);
}

static void login_draw_qr(void)
{
    int r, c, scale;
    const int border = 4;
    const float y0 = 44.0f;
    int size = s_qr_size;
    float box, x0;

    if (size <= 0) {
        return;
    }
    box = login_qr_box(&scale);
    x0 = 472.0f - box;
    ui_draw_rect(x0, y0, box, box, 0xFFFFFFFF);
    for (r = 0; r < size; r++) {
        c = 0;
        while (c < size) {
            int run;
            if (!qrcodegen_getModule(s_qr_data, c, r)) {
                c++;
                continue;
            }
            run = c;
            while (run < size && qrcodegen_getModule(s_qr_data, run, r)) run++;
            ui_draw_rect(x0 + (float)((border + c) * scale),
                         y0 + (float)((border + r) * scale),
                         (float)((run - c) * scale), (float)scale, 0xFF000000);
            c = run;
        }
    }
}

// Сон ломтиками, чтобы выход с экрана не ждал полный interval.
static void login_sleep_s(int seconds)
{
    int i;
    for (i = 0; i < seconds * 5 && !s_cancel; i++) {
        sceKernelDelayThread(200000);
    }
}

// Секунд с получения кодов (по часам — тикает каждый кадр, как у нас).
static int login_elapsed_s(void)
{
    unsigned long long now;
    if (!s_codes_ready || s_codes_us == 0) {
        return 0;
    }
    now = sceKernelGetSystemTimeWide();
    if (now < s_codes_us) {
        return 0;
    }
    return (int)((now - s_codes_us) / 1000000ULL);
}

// Проверить токен (как ya_init), сохранить. 0 = ок (s_result уже 0).
static int login_finish(const char *tok)
{
    int frc = net_client_fetch_user_info(tok, &s_user);
    logLine("login: user info rc=%d\n", frc);
    if (frc != 0) {
        snprintf(s_msg, sizeof(s_msg), "Ошибка сети. (%d)", frc);
        s_result = -1;
        return -1;
    }
    if (token_loader_save(tok) != 0) {
        snprintf(s_msg, sizeof(s_msg), "Ошибка записи.");
        s_result = -1;
        return -1;
    }
    playback_reporter_set_account(s_user.uid, tok);
    s_result = 0;
    logLine("login: ok\n");
    logger_flush();
    return 0;
}

// Вход по QR (Яндекс Паспорт). QR обновляется сам по таймеру/протуханию.
static void login_qr_flow(YaQrAuth *ctx)
{
    char tok[TOKEN_LOADER_CAPACITY];
    int regen, net_err = 0;

    for (regen = 0; regen < QR_MAX_REGEN && !s_cancel; regen++) {
        int r;
        s_codes_ready = 0;
        s_qr_size = 0;
        s_msg[0] = '\0';
        r = ya_qr_begin(ctx, s_qr_text, sizeof(s_qr_text), s_msg, sizeof(s_msg));
        if (s_cancel) break;
        if (r != 0) {
            if (!s_msg[0]) snprintf(s_msg, sizeof(s_msg), "Не вышло (%d)", r);
            s_result = -1;
            logLine("login: qr begin failed %d\n", r);
            return;
        }
        login_qr_encode(s_qr_text);
        if (s_qr_size <= 0) {
            snprintf(s_msg, sizeof(s_msg), "QR не помещается.");
            s_result = -1;
            return;
        }
        s_dc.expires_in = QR_REFRESH_S;
        s_codes_us = sceKernelGetSystemTimeWide();
        s_codes_ready = 1;
        logLine("login: qr shown (regen %d), polling\n", regen);
        logger_flush();

        for (;;) {
            login_sleep_s(QR_POLL_S);
            if (s_cancel) return;
            if (login_elapsed_s() >= QR_REFRESH_S) {
                logLine("login: qr refresh by timer\n");
                break;  // новый QR
            }
            s_tries++;
            r = ya_qr_poll(ctx, tok, sizeof(tok), s_msg, sizeof(s_msg));
            s_lastrc = r;
            if (r == 1) {
                s_msg[0] = '\0';
                login_finish(tok);
                memset(tok, 0, sizeof(tok));
                return;
            }
            if (r == 0) {
                net_err = 0;
                continue;
            }
            if (r == -2) {
                break;  // QR протух — новый
            }
            // Сеть/API: даём пару шансов, потом показываем ошибку.
            if (++net_err >= 3) {
                s_result = -1;
                logLine("login: qr poll failed %d\n", r);
                return;
            }
        }
    }
    if (!s_cancel && s_result != 0) {
        snprintf(s_msg, sizeof(s_msg), "QR не подтверждён. X: заново");
        s_result = -1;
    }
}

static void login_device_flow(YaDeviceAuth *ctx)
{
    char tok[TOKEN_LOADER_CAPACITY];
    int r;
    int interval;

    if (!s_device_id[0]) {
        ya_device_id(s_device_id, sizeof(s_device_id));
    }

    // Шаг 1: запрос кодов (как do_login_begin).
    s_codes_ready = 0;
    s_qr_size = 0;
    r = ya_device_begin(ctx, s_device_id, &s_dc);
    if (r != 0) {
        snprintf(s_msg, sizeof(s_msg), "Не вышло (%d) %s", r, s_dc.err);
        s_result = -1;
        logLine("login: begin failed %d\n", r);
        logger_flush();
        return;
    }
    s_codes_ready = 1;
    s_codes_us = sceKernelGetSystemTimeWide();
    /* QR открывает страницу ввода кода. Полный URL с кодом (?user_code=)
     * Яндекс игнорирует (проверено на железе) — сервер не отдаёт
     * verification_uri_complete, поэтому префилла нет. */
    snprintf(s_qr_text, sizeof(s_qr_text), "%s", s_dc.verify_url);
    logLine("login: qr url=%s\n", s_qr_text);
    login_qr_encode(s_qr_text);
    logLine("login: code ready, polling\n");
    logger_flush();

    // Шаг 2: опрос раз в interval (как login_poll_tick).
    interval = s_dc.interval;
    if (interval <= 0) {
        interval = 5;
    }
    for (;;) {
        if (s_cancel) {
            break;
        }
        login_sleep_s(interval);
        if (s_cancel) {
            break;
        }
        // Коды протухли — дальше сервер скажет expired_token.
        if (s_dc.expires_in > 0 && login_elapsed_s() >= s_dc.expires_in) {
            snprintf(s_msg, sizeof(s_msg), "Время вышло, повтори.");
            s_result = -1;
            break;
        }
        s_tries++;
        r = ya_device_poll(ctx, s_dc.device_code, tok, sizeof(tok));
        s_lastrc = r;
        if (r == 1) {
            // Проверка токена (как ya_init) и сохранение.
            if (login_finish(tok) != 0) {
                break;
            }
            return;
        }
        if (r < 0) {
            // Как в нашем main.c: -2 = отклонён/протух, иначе сеть.
            if (r == -2) {
                snprintf(s_msg, sizeof(s_msg),
                         "Код отклонён/протух. Начни заново. (%d)", r);
            } else {
                snprintf(s_msg, sizeof(s_msg), "Ошибка сети. (%d)", r);
            }
            s_result = -1;
            break;
        }
        // r == 0: ещё не подтвердили — ждём дальше.
    }

    if (s_cancel) {
        logLine("login: cancelled\n");
    } else if (s_result != 0) {
        s_result = -1;
        logLine("login: failed\n");
    }
    logger_flush();
    return;
}

static int login_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    logLine("login: worker start mode=%d\n", s_mode);
    net_tls_cancel_bind((volatile int *)&s_cancel);
    if (s_mode == 0) {
        YaQrAuth *ctx = ya_qr_create();
        if (ctx) {
            login_qr_flow(ctx);
            ya_qr_destroy(ctx);
        } else {
            snprintf(s_msg, sizeof(s_msg), "Недостаточно памяти.");
            s_result = -1;
        }
        net_tls_cancel_unbind();
        if (s_cancel) {
            logLine("login: cancelled\n");
        } else if (s_result != 0) {
            s_result = -1;
            logLine("login: failed\n");
        }
        logger_flush();
        return 0;
    }
    YaDeviceAuth *ctx = ya_device_create();
    if (ctx) {
        login_device_flow(ctx);
        ya_device_destroy(ctx);
    } else {
        snprintf(s_msg, sizeof(s_msg), "Недостаточно памяти.");
        s_result = -1;
    }
    net_tls_cancel_unbind();
    return 0;
}

// Дождаться воркера (ограниченно): TLS-ожидания прерываются cancel-флагом
// за сотни мс. Живой тред не удаляем: on_enter подождёт его снова.
static void login_join_worker(void)
{
    SceUInt timeout_us;

    if (s_tid < 0) {
        return;
    }
    timeout_us = 8000000U;
    if (sceKernelWaitThreadEnd(s_tid, &timeout_us) == 0) {
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
    }
}

static void login_start_worker(void)
{
    s_cancel = 1;
    login_join_worker();
    if (s_tid >= 0) {
        return;  // старый воркер ещё висит — новый не плодим
    }
    s_cancel = 0;
    s_result = -2;
    s_applied = 0;
    s_codes_ready = 0;
    s_qr_size = 0;
    s_tries = 0;
    s_lastrc = 0;
    s_codes_us = 0;
    s_msg[0] = '\0';
    memset(&s_dc, 0, sizeof(s_dc));
    memset(&s_user, 0, sizeof(s_user));
    s_tid = sceKernelCreateThread("login_worker", login_worker,
                                  0x18, 64 * 1024, 0, NULL);
    if (s_tid < 0) {
        logLine("login: create thread failed 0x%08X\n", s_tid);
        snprintf(s_msg, sizeof(s_msg), "Нет потока. (%d)", (int)s_tid);
        s_result = -1;
        return;
    }
    if (sceKernelStartThread(s_tid, 0, NULL) < 0) {
        logLine("login: start thread failed\n");
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
        snprintf(s_msg, sizeof(s_msg), "Нет потока.");
        s_result = -1;
        return;
    }
    logLine("login: worker started\n");
}

void ui_screen_device_login_on_enter(AppState *state)
{
    (void)state;
    logLine("login: enter\n");
    login_start_worker();
}

void ui_screen_device_login_on_exit(AppState *state)
{
    (void)state;
    logLine("login: exit\n");
    s_cancel = 1;
    login_join_worker();
}

void ui_screen_device_login_update(AppState *state)
{
    if (s_result == 0 && !s_applied && state) {
        memcpy(&state->currentUser, &s_user, sizeof(s_user));
        s_applied = 1;
        logLine("login: profile applied -> menu\n");
        logger_flush();
        app_state_reset(state, SCREEN_MENU);
    }
}

void ui_screen_device_login_handle_input(AppState *state, const InputState *input)
{
    (void)state;
    if (s_result == 0) {
        return;  // вход уже выполнен, ждём перехода в меню
    }
    if (input->pressed & PSP_CTRL_TRIANGLE) {
        s_mode = s_mode ? 0 : 1;
        logLine("login: mode -> %s\n", s_mode ? "code" : "qr");
        login_start_worker();
    } else if (input->pressed & PSP_CTRL_CROSS) {
        logLine("login: retry requested\n");
        login_start_worker();
    }
}

void ui_screen_device_login_render(const AppState *state)
{
    char line[192];
    int left = 0;
    int scale = 0;
    float text_w = 440.0f;

    (void)state;
    ui_draw_clear(UI_COLOR_BACKGROUND);
    ui_common_draw_header(locale_get(LOCALE_LOGIN_TITLE));

    if (s_codes_ready && s_qr_size > 0) {
        // Текст слева от QR, с отступом.
        text_w = 472.0f - login_qr_box(&scale) - 16.0f - 16.0f;
        if (text_w < 120.0f) text_w = 120.0f;
    }
    if (s_codes_ready && s_dc.expires_in > 0) {
        left = s_dc.expires_in - login_elapsed_s();
        if (left < 0) {
            left = 0;
        }
    }

    if (s_result == 0) {
        ui_draw_text(16.0f, 60.0f, locale_get(LOCALE_LOGIN_OK), UI_COLOR_ACTIVE);
    } else if (s_mode == 0) {
        if (!s_codes_ready && s_result == -2) {
            ui_draw_text(16.0f, 60.0f, locale_get(LOCALE_LOGIN_QR_REQUEST),
                         UI_COLOR_ACCENT);
        } else if (s_codes_ready) {
            text_render_clipped(16.0f, 56.0f, locale_get(LOCALE_LOGIN_QR_SCAN),
                                UI_COLOR_PRIMARY, text_w);
            text_render_clipped(16.0f, 74.0f, locale_get(LOCALE_LOGIN_QR_CONFIRM),
                                UI_COLOR_PRIMARY, text_w);
            snprintf(line, sizeof(line), locale_get(LOCALE_LOGIN_QR_LEFT),
                     left, s_tries);
            text_render_clipped(16.0f, 110.0f, line, UI_COLOR_ACTIVE, text_w);
            login_draw_qr();
        }
    } else {
        if (!s_codes_ready && s_result == -2) {
            ui_draw_text(16.0f, 60.0f, locale_get(LOCALE_LOGIN_REQUEST), UI_COLOR_ACCENT);
        } else if (s_codes_ready) {
            text_render_clipped(16.0f, 52.0f, locale_get(LOCALE_LOGIN_OPEN),
                                UI_COLOR_PRIMARY, text_w);
            snprintf(line, sizeof(line), "%.60s", s_dc.verify_url);
            text_render_clipped(16.0f, 68.0f, line, UI_COLOR_ACTIVE, text_w);
            text_render_clipped(16.0f, 92.0f, locale_get(LOCALE_LOGIN_ENTER_CODE),
                                UI_COLOR_PRIMARY, text_w);
            snprintf(line, sizeof(line), "%.20s", s_dc.user_code);
            ui_draw_text(40.0f, 116.0f, line, UI_COLOR_ACCENT);
            snprintf(line, sizeof(line), locale_get(LOCALE_LOGIN_LEFT),
                     left, s_tries);
            text_render_clipped(16.0f, 150.0f, line, UI_COLOR_ACTIVE, text_w);
            login_draw_qr();
        }
    }
    if (s_msg[0]) {
        text_render_clipped(16.0f, 172.0f, s_msg, UI_COLOR_ERROR, text_w);
    }
    if (s_result != 0) {
        text_render_clipped(16.0f, 224.0f,
                            locale_get(s_mode ? LOCALE_LOGIN_TO_QR : LOCALE_LOGIN_TO_CODE),
                            UI_COLOR_INACTIVE, text_w);
        if (s_result == -1) {
            text_render_clipped(16.0f, 240.0f, locale_get(LOCALE_LOGIN_RETRY_PROMPT),
                                UI_COLOR_INACTIVE, text_w);
            text_render_clipped(16.0f, 254.0f,
                                "O: \xD0\x9F\xD1\x80\xD0\xBE\xD0\xBF\xD1\x83\xD1\x81\xD1\x82\xD0\xB8\xD1\x82\xD1\x8C (\xD0\xBE\xD1\x84\xD0\xBB\xD0\xB0\xD0\xB9\xD0\xBD)",
                                UI_COLOR_INACTIVE, text_w);
        } else {
            text_render_clipped(16.0f, 242.0f,
                                "O: \xD0\x9F\xD1\x80\xD0\xBE\xD0\xBF\xD1\x83\xD1\x81\xD1\x82\xD0\xB8\xD1\x82\xD1\x8C (\xD0\xBE\xD1\x84\xD0\xBB\xD0\xB0\xD0\xB9\xD0\xBD)",
                                UI_COLOR_INACTIVE, text_w);
        }
    }
}
