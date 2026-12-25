#include "core/io_profile.h"
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <psppower.h>
#include <pspmodulemgr.h>
#include <psploadexec.h>
#include <pspdebug.h>
#include <pspiofilemgr.h>
#include <pspsysmem.h>
#include <string.h>
#include <stdio.h>
#include <sys/select.h>
#include <curl/curl.h>

#include "app/app_state.h"
#include "hal/hal_input.h"
#include "hal/hal_gpu.h"
#include "fonts/text.h"
#include "ui/ui_draw.h"
#include "ui/ui_screens.h"
#include "core/libc_runtime.h"
#include "services/image_loader.h"
#include "services/cover_manager.h"
#include "services/eq.h"
#include "services/download_settings.h"
#include "services/ym_uncensored.h"
#include "services/ym_lyrics.h"
#include "services/screen_idle.h"
#include "services/cpu_clock.h"
#include "services/system_status.h"
#include "services/playback_controller.h"
#include "services/wave.h"
#include "services/audio_player.h"
#include "services/net_client.h"
#include "core/logger.h"
#include "core/fs.h"
#include "core/mem_probe.h"
#include "services/systemctrl_rng.h"
#include "services/token_loader.h"

#define LOGGER_PATH "data/logs/app.log"

#define LOG_INIT() \
    do { \
        logger_init(LOGGER_PATH); \
        logLine("app: start\n"); \
        logLine("app: BUILD " __DATE__ " " __TIME__ "\n"); \
        logger_flush(); \
    } while (0)
#define LOG_FLUSH() logger_flush()
#define LOG_SHUTDOWN() logger_shutdown()

#ifndef EXIT_STAGE
#define EXIT_STAGE 0
#endif

// AppState (~60 KB with reduced arrays), use static allocation
static AppState s_app_state;

// Ready flags for graceful shutdown
static int hal_gpu_ready = 0;
static int text_ready = 0;
static int ui_draw_ready = 0;
static int ui_screens_ready = 0;
static int hal_input_ready = 0;

static void log_heap_state(const char *stage)
{
    MemProbeSample sample;
    u32 heap_budget_left;

    if (!mem_probe_latest(&sample)) return;
    heap_budget_left = sample.heap_configured > sample.heap_used
                           ? sample.heap_configured - sample.heap_used : 0;

    logLine("mem: sample stage=%s sample_us=%llu heap_configured=%u "
            "heap_used=%u heap_budget_left=%u partition_free=%u "
            "partition_largest_free=%u\n",
            stage,
            (unsigned long long)sample.time_us,
            (unsigned int)sample.heap_configured,
            (unsigned int)sample.heap_used,
            (unsigned int)heap_budget_left,
            (unsigned int)sample.partition_free,
            (unsigned int)sample.partition_largest_free);
}

typedef enum {
    EXIT_STAGE_NONE = 0,
    EXIT_STAGE_AFTER_LOGGER = 1,
    EXIT_STAGE_AFTER_FS = 2,
} ExitStage;

static int exit_on_stage(ExitStage stage)
{
    if (EXIT_STAGE == stage) {
        sceKernelExitGame();
        return 1;
    }
    return 0;
}

static void log_data_paths(void)
{
    char log_path[512];
    if (fs_make_abs_path("data/logs/app.log", log_path, sizeof(log_path)) == 0) {
        logLine("app: log path '%s'\n", log_path);
    } else {
        logLine("app: log path 'data/logs/app.log'\n");
    }

    char cwd[256];
    if (fs_get_cwd(cwd, sizeof(cwd)) == 0) {
        logLine("app: cwd abs '%s'\n", cwd);
    } else {
        logLine("app: cwd unavailable\n");
    }
}

static volatile int s_exit_requested = 0;

/* Exit callback - called when user presses HOME button */
static int exit_callback(int arg1, int arg2, void *common)
{
    (void)arg1;
    (void)arg2;
    (void)common;
    /* The main thread owns worker quiescence and the final log close. */
    s_exit_requested = 1;
    return 0;
}

/* Флаг событий питания (сон/пробуждение/переключатель). Ставит колбэк,
// разбирает главный цикл: там можно писать в лог. */
static volatile int s_power_event = 0;

static void power_callback(int unknown, int power_info)
{
    (void)unknown;
    s_power_event = power_info;
    /* Диагностика внезапных выключений: что именно сообщила прошивка. */
    logLine("power: callback info=0x%08X battery=%d%% low=%d\n",
            (unsigned int)power_info, (int)scePowerGetBatteryLifePercent(),
            (int)scePowerIsLowBattery());
    fs_flush_deferred();  /* настройки не должны потеряться при сне/выключении */
    logger_flush_now();
}

/* Callback thread - handles system callbacks */
static int callback_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
    if (cbid < 0) {
        logLine("app: failed to create exit callback: %d\n", cbid);
        return -1;
    }
    if (sceKernelRegisterExitCallback(cbid) < 0) {
        logLine("app: failed to register exit callback\n");
        return -1;
    }
    logLine("app: exit callback registered\n");
    {
        int pcbid = sceKernelCreateCallback("Power Callback",
                                            (void *)power_callback, NULL);
        if (pcbid >= 0) {
            int slot = scePowerRegisterCallback(-1, pcbid);
            logLine("app: power callback slot=%d\n", slot);
        } else {
            logLine("app: failed to create power callback: %d\n", pcbid);
        }
    }
    sceKernelSleepThreadCB();
    return 0;
}

static int setup_callbacks(void)
{
    int thid = sceKernelCreateThread("callback_thread", callback_thread, 0x11, 0x10000, 0, NULL);
    if (thid < 0) {
        logLine("app: failed to create callback thread: %d\n", thid);
        return -1;
    }
    if (sceKernelStartThread(thid, 0, NULL) < 0) {
        logLine("app: failed to start callback thread\n");
        return -1;
    }
    logLine("app: callback thread started\n");
    return thid;
}

PSP_MODULE_INFO("YMPSP", 0, 1, 1);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
/* Приоритет main — дефолтный 0x20. НЕ понижать: на реальной PSP с main
 * ниже 0x20 (пробовали 0x2C) каждая операция с Memory Stick и кадр ждали
 * кратно ~2.1 с при простое CPU (запуск 7 c -> 100+ c). Чтобы сеть не
 * голодала под тяжёлым кадром, наоборот подняты потоки сетевого стека:
 * callout/netintr = 0x1F (net_client.c), т.е. выше main. */
PSP_MAIN_THREAD_STACK_SIZE_KB(1024);  // 1 МБ: парсинг JSON идёт в рабочих потоках; на PSP-1000 системной памяти мало
#ifdef YM_PSPLINK_DEBUG
PSP_HEAP_SIZE_KB(12288);  // под PSPLINK часть пользовательской памяти занята им
#else
PSP_HEAP_SIZE_KB(16384);  // 16MB heap - increased from 8MB for cJSON (149k allocations, ~4MB peak)
#endif

int main(int argc, char *argv[])
{
    int exit_code = 1;
    u64 last_log_flush_us = 0;
    u64 last_heap_log_us = 0;

#ifdef YM_PSPLINK_DEBUG
    /* Отладка через PSPLINK: PRX запускается как host0:/ympsp.prx, и cwd из
     * argv[0] указал бы на ПК. Данные (токен, кэш, шрифты, ассеты) лежат на
     * карте консоли — переходим туда. */
    (void)argc;
    (void)argv;
    sceIoChdir("ms0:/PSP/GAME/yandex_music_psp");
#else
    // Set CWD from argv[0] - required for relative paths to work
    if (argc > 0 && argv[0]) {
        char cwd[256];
        strncpy(cwd, argv[0], sizeof(cwd) - 1);
        cwd[sizeof(cwd) - 1] = '\0';
        char *last_slash = strrchr(cwd, '/');
        if (last_slash) {
            *last_slash = '\0';
            sceIoChdir(cwd);
        }
    }
#endif

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return 1;

    /* Мьютекс для strtod/cJSON до старта любых потоков (core/libc_runtime.h). */
    if (ym_libc_guard_init() < 0) {
        curl_global_cleanup();
        return 1;
    }

    // Initialize fs module
    if (fs_init() != 0) {
        curl_global_cleanup();
        return 1;
    }
    if (token_loader_init() != 0) {
        curl_global_cleanup();
        return 1;
    }

    download_settings_init();
    /* Эквалайзер: читает config/eq.cfg (нет файла = Off). */
    eq_init();

    LOG_INIT();
    ym_uncensored_init();
    ym_lyrics_init();
    if (cpu_clock_init() < 0) {
        goto cleanup;
    }
    if (exit_on_stage(EXIT_STAGE_AFTER_LOGGER)) {
        return 0;
    }

    /* Verify the same ARK SystemCtrlForUser RNG used by TLS. */
    systemctrl_rng_probe();
    logger_flush();

    /* Setup system callbacks (HOME button support) - early to handle exit during initialization */
    if (setup_callbacks() < 0) {
        logLine("app: warning: failed to setup callbacks, HOME button may not work\n");
    }

    logLine("app: init - log_data_paths\n");
    log_data_paths();
    if (exit_on_stage(EXIT_STAGE_AFTER_FS)) {
        return 0;
    }

    logLine("app: init - hal_gpu_init\n");
    LOG_FLUSH();  // Flush before GPU init to see progress
    if (hal_gpu_init() < 0) {
        logLine("app: GPU initialization failed\n");
        goto cleanup;
    }
    hal_gpu_ready = 1;
    logLine("app: GPU initialized successfully\n");
    LOG_FLUSH();  // Flush after successful GPU init

    logLine("app: init - text_init\n");
    if (text_init() < 0) {
        logLine("app: text initialization failed (font not found)\n");
        goto cleanup;
    }
    text_ready = 1;
    logLine("app: text initialized successfully\n");

    logLine("app: init - ui_draw_init\n");
    if (ui_draw_init() < 0) {
        logLine("app: UI draw initialization failed\n");
        goto cleanup;
    }
    ui_draw_ready = 1;

    system_status_init();
    logLine("app: init - ui_screens_init\n");
    if (ui_screens_init() < 0) {
        logLine("app: UI screens initialization failed\n");
        goto cleanup;
    }
    ui_screens_ready = 1;
    logLine("app: UI screens initialized successfully\n");
    LOG_FLUSH();  // Flush after successful UI init

    logLine("app: init - hal_input_init\n");
    if (hal_input_init() < 0) {
        logLine("app: input initialization failed\n");
        goto cleanup;
    }
    hal_input_ready = 1;

    if (screen_idle_init() < 0) {
        goto cleanup;
    }

    logLine("app: init - app_state_init\n");
    if (app_state_init(&s_app_state) < 0) {
        logLine("app: app state initialization failed\n");
        goto cleanup;
    }
    exit_code = 0;

    mem_probe_update(sceKernelGetSystemTimeWide());
    log_heap_state("initialized");
    logLine("app: entering main loop\n");
    logger_flush();
    u64 last_net_poll_us = 0;
    u64 note_pressed_us = 0;
    int wd_pos = -1;
    u64 wd_t0 = 0;
    int wd_stage = 0;
    while (1) {
        InputState input;
        u64 now_us;
        AudioPlayerSnapshot snap;
        int have_snap;

        hal_input_poll(&input);

        system_status_update((input.buttons &
                              (PSP_CTRL_VOLUP | PSP_CTRL_VOLDOWN)) != 0);
        screen_idle_service();

        if (s_exit_requested) break;

        if (ui_screens_has_fatal_resource_error()) {
            ui_screens_render(&s_app_state);
            now_us = sceKernelGetSystemTimeWide();
            logger_set_realtime_mode(0);
            if (last_log_flush_us == 0 ||
                (now_us - last_log_flush_us) >= 250000ULL) {
                logger_flush();
                last_log_flush_us = now_us;
            }
            continue;
        }

        /* События питания (сон/пробуждение/переключатель): сразу
         * перепроверяем сеть, а не ждём секундного тика. */
        if (s_power_event) {
            int ev = s_power_event;
            s_power_event = 0;
            logLine("app: power event 0x%08X, net recheck\n", ev);
            if (net_client_runtime_started()) net_client_poll();
        }

        now_us = sceKernelGetSystemTimeWide();
        /* Короткое нажатие ♪ с отпусканием меняет пресет; длительное
         * удержание остаётся системной кнопкой звука. */
        if (!input.note_valid) {
            note_pressed_us = 0;
        } else if (input.pressed & PSP_CTRL_NOTE) {
            note_pressed_us = now_us;
        } else if (note_pressed_us != 0 && !(input.buttons & PSP_CTRL_NOTE)) {
            if (now_us - note_pressed_us < 1000000ULL) {
                int p = eq_next_preset();
                eq_save();
                logLine("app: NOTE short -> eq preset %d\n", p);
            } else {
                logLine("app: NOTE long hold -> eq unchanged\n");
            }
            note_pressed_us = 0;
        }

        s_app_state.ui_now_us = now_us;
        mem_probe_update(now_us);

        ui_screens_update(&s_app_state, &input);
        if (net_client_requires_process_exit()) {
            sceKernelExitGame();
            return 1;
        }
        ui_screens_handle_input(&s_app_state, &input);
        ui_screens_render(&s_app_state);
        {
            static int power_frame_recorded;
            static SystemStatusSnapshot previous_power_frame;
            SystemStatusSnapshot power_frame;
            system_status_get_snapshot(&power_frame);
            if (!power_frame_recorded ||
                power_frame.power_online != previous_power_frame.power_online ||
                power_frame.battery_charging != previous_power_frame.battery_charging ||
                power_frame.battery_available != previous_power_frame.battery_available) {
                logLine("battery: frame done screen=%d online=%d charging=%d available=%d\n",
                        (int)app_state_get_current(&s_app_state), power_frame.power_online,
                        power_frame.battery_charging, power_frame.battery_available);
                previous_power_frame = power_frame;
                power_frame_recorded = 1;
            }
        }
        playback_controller_service();
        wave_service(app_state_get_current(&s_app_state) == SCREEN_NOW_PLAYING);
        ym_uncensored_maybe_start_sync();

        if (last_heap_log_us == 0 || now_us - last_heap_log_us >= 120000000ULL) {
            log_heap_state("periodic");
            last_heap_log_us = now_us;
        }

        /* Keep APCTL state current after the splash screen. Previously it was
         * polled only during startup, so a later network transition was
         * invisible and net_client_is_ready() remained stale. */
        if (net_client_runtime_started() &&
            (last_net_poll_us == 0 || now_us - last_net_poll_us >= 1000000ULL)) {
            net_client_poll();
            last_net_poll_us = now_us;
        }

        /* Watchdog: PLAYING, но позиция стоит — движок подвис (сон экрана,
         * умерший ME/поток). L1: перепроверка сети. L2: перезапуск трека. */
        have_snap = audio_player_get_snapshot(&snap);
        if (have_snap && snap.state == AUDIO_PLAYER_PLAYING &&
            snap.duration_ms > 0 &&
            snap.position_ms < snap.duration_ms - 5000) {
            if (snap.position_ms != wd_pos) {
                wd_pos = snap.position_ms;
                wd_t0 = now_us;
                wd_stage = 0;
            } else if (wd_stage == 0 && now_us - wd_t0 >= 8000000ULL) {
                wd_stage = 1;
                logLine("app: watchdog stall L1 net recheck pos=%d\n",
                        snap.position_ms);
                logger_flush();
                net_client_poll();
            } else if (wd_stage == 1 && now_us - wd_t0 >= 16000000ULL) {
                wd_stage = 2;
                logLine("app: watchdog stall L2 restart pos=%d\n",
                        snap.position_ms);
                logger_flush();
                playback_controller_play_current();
            }
        } else {
            wd_pos = have_snap ? snap.position_ms : -1;
            wd_t0 = now_us;
            wd_stage = 0;
        }

        /* Memory Stick writes can block for 50-180 ms. Never flush while the
         * audio path is real-time; retain logs in RAM and flush afterwards. */
        AudioPlayerState audio_state = audio_player_get_state();
        int realtime = audio_state == AUDIO_PLAYER_OPENING ||
                       audio_state == AUDIO_PLAYER_PLAYING ||
                       audio_state == AUDIO_PLAYER_BUFFERING ||
                       audio_state == AUDIO_PLAYER_STOPPING;
        logger_set_realtime_mode(realtime);
        if (!realtime &&
            (last_log_flush_us == 0 || (now_us - last_log_flush_us) >= 250000ULL)) {
            logger_flush();
            last_log_flush_us = now_us;
        }

        // Browser cover uploads are processed only in browsing mode.
        if (app_state_get_resource_mode(&s_app_state) == APP_MODE_BROWSING) {
            cover_manager_process_pending();
        }
    }

cleanup:
    if (ui_screens_ready) {
        /* ui_screens_shutdown is join-only. Whether every join succeeds or not,
         * no application/network destructor runs in this process. */
        int profile_quiesced = ui_screens_shutdown() == 0;
        ym_lyrics_shutdown();
        ym_uncensored_shutdown();
        if (profile_quiesced) {
            int profile_rc = io_profile_save();
            logLine("io_profile: save rc=%d path=data/io_profile.bin\n", profile_rc);
        } else {
            logLine("io_profile: not saved: workers not quiescent\n");
        }
        logLine("app: shutdown\n");
        LOG_FLUSH();
        fs_flush_deferred();
        LOG_SHUTDOWN();
        fs_shutdown();
        sceKernelExitGame();
        return exit_code;
    }
    if (hal_input_ready) {
        hal_input_shutdown();
    }
    app_state_shutdown(&s_app_state);
    if (ui_draw_ready) {
        ui_draw_shutdown();
    }
    if (text_ready) {
        text_shutdown();
    }
    if (hal_gpu_ready) {
        hal_gpu_shutdown();
    }
    ym_lyrics_shutdown();
    ym_uncensored_shutdown();
    logLine("app: shutdown\n");
    LOG_FLUSH();
    fs_flush_deferred();
    LOG_SHUTDOWN();
    fs_shutdown();
    sceKernelExitGame();
    return exit_code;
}
