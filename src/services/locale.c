#include "services/locale.h"

#include <string.h>
#include <stdio.h>
#include "core/logger.h"

// Locale string tables - компилируемые таблицы для каждого языка
// Формат: [LOCALE_KEY][LANGUAGE] = "string"

static const char *s_locale_strings[LOCALE_COUNT][LOCALE_LANG_COUNT] = {
    // Splash screen
    [LOCALE_SPLASH_INITIALIZING] = { "Initializing...", "Инициализация..." },
    [LOCALE_SPLASH_STORAGE] = { "storage", "хранилище" },
    [LOCALE_SPLASH_CACHE] = { "cache", "кэш" },
    [LOCALE_SPLASH_INDEX] = { "index", "индекс" },
    [LOCALE_SPLASH_LOCALE] = { "locale", "локализация" },
    [LOCALE_SPLASH_TOKEN] = { "token", "токен" },
    [LOCALE_SPLASH_NET] = { "net", "сеть" },
    [LOCALE_SPLASH_AUTH] = { "auth", "авторизация" },
    [LOCALE_SPLASH_TOKEN_ERROR] = { "token error", "ошибка токена" },
    [LOCALE_SPLASH_NET_ERROR] = { "net error", "ошибка сети" },
    [LOCALE_SPLASH_WLAN_OFF] = { "Turn on the WLAN switch", "Включите переключатель WLAN" },
    [LOCALE_SPLASH_AUTH_ERROR] = { "auth error", "ошибка авторизации" },
    [LOCALE_SPLASH_WAVE] = { "Restoring My Wave", "Восстановление Волны" },
    [LOCALE_SPLASH_RETRY_PROMPT] = { "X: retry", "X: повторить" },
    [LOCALE_SPLASH_EXIT_PROMPT] = { "START+SELECT: exit", "START+SELECT: выход" },
    
    // Menu
    [LOCALE_MENU_TITLE] = { "Menu", "Меню" },
    [LOCALE_MENU_NOW_PLAYING] = { "Now Playing", "Сейчас играет" },
    [LOCALE_MENU_ALBUMS] = { "Albums", "Альбомы" },
    [LOCALE_MENU_PLAYLISTS] = { "Playlists", "Плейлисты" },
    [LOCALE_MENU_ACCOUNT] = { "Account", "Аккаунт" },
    [LOCALE_MENU_ARTISTS] = { "Artists", "Исполнители" },
    [LOCALE_MENU_SETTINGS] = { "Settings", "Настройки" },
    [LOCALE_MENU_CPU_CLOCK] = { "CPU clock", "Частота CPU" },
    [LOCALE_UNIT_MHZ] = { "MHz", "МГц" },
    [LOCALE_UNIT_BIT] = { "bit", "бит" },
    [LOCALE_SETTINGS_PLAYBACK] = { "Playback", "Воспроизведение" },
    [LOCALE_SETTINGS_DISPLAY] = { "Display", "Экран" },
    [LOCALE_SETTINGS_DIAGNOSTICS] = { "Diagnostics", "Диагностика" },
    [LOCALE_MENU_AUDIO_QUALITY] = { "Quality", "Качество" },
    [LOCALE_MENU_AUDIO_CODEC] = { "Codec", "Кодек" },
    [LOCALE_MENU_UNCENSORED] = { "Anti-censorship", "Антицензура" },
    [LOCALE_MENU_RETAIN_DOWNLOADS] = { "Keep downloaded tracks", "Сохранять скачанные треки" },
    [LOCALE_MENU_AUTOPLAY] = { "Autoplay on startup", "Автозапуск трека" },
    [LOCALE_MENU_SPEED_TEST] = { "Speed Test", "Тест скорости" },
    [LOCALE_SPEED_TEST_RUN] = { "X: run", "X: запустить" },
    [LOCALE_SPEED_TEST_RUNNING] = { "Running...", "Идёт тест..." },
    [LOCALE_SPEED_TEST_NO_TRACK] = { "No track", "Нет трека" },
    [LOCALE_SPEED_TEST_FAILED] = { "Failed", "Ошибка" },
    [LOCALE_MENU_LOGS] = { "Logs", "Логи" },
    [LOCALE_GLOW_STYLE_SPECTRUM] = { "Winamp: Spectrum", "Winamp: Спектр" },
    [LOCALE_GLOW_STYLE_SCOPE] = { "Winamp: Scope", "Winamp: Осциллограф" },
    [LOCALE_GLOW_STYLE_RADIAL] = { "Winamp: Radial", "Winamp: Круг" },
    [LOCALE_MENU_IDLE] = { "Idle", "Бездействие" },
    [LOCALE_IDLE_FADE] = { "Dim", "Полупрозрачно" },
    [LOCALE_IDLE_HIDE] = { "Hide", "Скрыть" },
    [LOCALE_IDLE_COVER] = { "Fullscreen cover", "Обложка на весь экран" },
    [LOCALE_MENU_IDLE_DELAY] = { "Idle after", "Бездействие через" },
    [LOCALE_MENU_SCREEN_OFF] = { "Screen off after", "Выключение экрана" },
    [LOCALE_MENU_SCREEN_OFF_ON_POWER] = { "Screen off on external power", "Гасить экран при внешнем питании" },
    [LOCALE_YES] = { "Yes", "Да" },
    [LOCALE_NO] = { "No", "Нет" },
    [LOCALE_NEVER] = { "Never", "Никогда" },
    [LOCALE_UNIT_MIN] = { "min", "мин" },
    [LOCALE_UNIT_SEC] = { "s", "с" },
    [LOCALE_MENU_THEME] = { "Theme", "Тема" },
    [LOCALE_THEME_DEFAULT] = { "Default", "Стандарт" },
    [LOCALE_THEME_GRI] = { "Nixie (GRI)", "ГРИ (газоразрядная)" },
    [LOCALE_THEME_PDP] = { "Plasma (PDP)", "PDP (плазма)" },
    [LOCALE_THEME_COVER] = { "Cover colors", "Цвета обложки" },
    [LOCALE_SETTING_OFF] = { "Off", "Выкл" },
    [LOCALE_SETTING_ON] = { "On", "Вкл" },
    [LOCALE_MENU_GLOW_STYLE] = { "Glow", "Свечение" },
    [LOCALE_GLOW_STYLE_CLASSIC] = { "Classic", "Классика" },
    [LOCALE_GLOW_STYLE_STRANDS] = { "Threads", "Нити" },
    [LOCALE_GLOW_STYLE_WEB] = { "Web", "Веб" },
    [LOCALE_GLOW_STYLE_OFF] = { "Off", "Выкл." },
    [LOCALE_GLOW_STYLE_ACCENT] = { "Server accent color", "Акцентный цвет" },
    [LOCALE_MENU_SELECT_PROMPT] = { "X: select", "X: выбрать" },
    [LOCALE_MENU_BACK_PROMPT] = { "O: back", "O: назад" },
    [LOCALE_MENU_EXIT_PROMPT] = { "START+SELECT: exit", "START+SELECT: выход" },
    
    // Screens
    [LOCALE_SCREEN_NOW_PLAYING] = { "Now Playing", "Сейчас играет" },
    [LOCALE_SCREEN_ALBUMS] = { "Albums", "Альбомы" },
    [LOCALE_SCREEN_PLAYLIST_LIST] = { "Playlists", "Плейлисты" },
    [LOCALE_SCREEN_PLAYLIST_TITLE] = { "Playlist %s", "Плейлист %s" },
    [LOCALE_SCREEN_ACCOUNT] = { "Account", "Аккаунт" },
    [LOCALE_SCREEN_ARTIST] = { "Artist", "Исполнитель" },
    [LOCALE_ARTIST_PLAY_PROMPT] = { "[]: play top", "[]: играть топ" },
    [LOCALE_SCREEN_EMPTY] = { "(empty)", "(пусто)" },
    [LOCALE_SCREEN_PLACEHOLDER] = { "(placeholder)", "(заглушка)" },
    
    // Account screen
    [LOCALE_ACCOUNT_USER] = { "User", "Пользователь" },
    [LOCALE_ACCOUNT_UID] = { "UID", "UID" },
    [LOCALE_ACCOUNT_SUBSCRIPTION_ACTIVE] = { "Subscription: Active", "Подписка: Активна" },
    [LOCALE_ACCOUNT_SUBSCRIPTION_INACTIVE] = { "Subscription: Inactive", "Подписка: Неактивна" },
    [LOCALE_ACCOUNT_SUBSCRIPTION_EXPIRES] = { "Expires", "Истекает" },
    
    // Playlists
    [LOCALE_PLAYLIST_OPEN_PROMPT] = { "X: open playlist", "X: открыть плейлист" },
    [LOCALE_PLAYLIST_BACK_PROMPT] = { "O: back", "O: назад" },

    // Playlist load errors
    [LOCALE_LOAD_ERR_RATELIMIT] = { "Too many requests, try later", "Слишком много запросов, позже" },
    [LOCALE_LOAD_ERR_NOCONN]    = { "No connection", "Нет соединения" },
    [LOCALE_LOAD_ERR_GENERIC]   = { "Load error", "Ошибка загрузки" },
    
    // Tracks
    [LOCALE_TRACK_PLAY_PROMPT] = { "X: play", "X: воспроизвести" },
    [LOCALE_TRACK_BACK_PROMPT] = { "O: back", "O: назад" },
    [LOCALE_NOW_PLAYING_TOGGLE_PROMPT] = { "START: play/pause", "START: играть/пауза" },
    [LOCALE_NOW_PLAYING_SHUFFLE_PROMPT] = { "[]: shuffle", "[]: перемешать" },
    [LOCALE_NOW_PLAYING_LIKE_PROMPT] = { "/\\: like", "/\\: лайк" },
    
    // Albums
    [LOCALE_ALBUM_OPEN_PROMPT] = { "X: open album", "X: открыть альбом" },
    [LOCALE_ALBUM_BACK_PROMPT] = { "O: back", "O: назад" },
    
    // Playlist info
    [LOCALE_PLAYLIST_TRACKS] = { "tracks", "треков" },
    [LOCALE_PLAYLIST_LIKED_TRACKS] = { "Liked tracks", "Мне нравится" },
    
    // Track info
    [LOCALE_TRACK_EXPLICIT] = { "[E]", "[E]" },

    // Track download flow
    [LOCALE_TRACK_DOWNLOAD_PROMPT]  = { "[] download",      "[] скачать" },
    [LOCALE_TRACK_DOWNLOAD_ALREADY] = { "Already cached",   "Уже скачан" },
    [LOCALE_TRACK_DOWNLOADING]      = { "Downloading...",   "Скачивание..." },
    [LOCALE_TRACK_DOWNLOAD_OK]      = { "Download OK",      "Скачано" },
    [LOCALE_TRACK_DOWNLOAD_ERROR]   = { "Download failed",  "Ошибка загрузки" },

    // Playlist screen tabs
    [LOCALE_TAB_MY_PLAYLISTS]    = { "You collected", "Вы собрали" },
    [LOCALE_TAB_LIKED_PLAYLISTS] = { "You liked",     "Вам понравилось" },
    [LOCALE_PLAYLIST_MODIFIED]   = { "upd.",          "изм." },
    [LOCALE_PLAYLIST_TAB_PROMPT] = { "L/R: tab",    "L/R: вкладка" },

    // Net info screen
    [LOCALE_MENU_NET_INFO]          = { "Net Info",       "Сеть" },
    [LOCALE_SCREEN_NET_INFO]        = { "Net Info",       "Информация о сети" },
    [LOCALE_NET_INFO_NOT_CONNECTED] = { "Not connected",  "Нет соединения" },
    [LOCALE_NET_INFO_PROFILE]       = { "Profile",        "Профиль" },
    [LOCALE_NET_INFO_SSID]          = { "SSID",           "SSID" },
    [LOCALE_NET_INFO_BSSID]         = { "BSSID",          "BSSID" },
    [LOCALE_NET_INFO_SECURITY]      = { "Security",       "Защита" },
    [LOCALE_NET_INFO_CHANNEL]       = { "Channel",        "Канал" },
    [LOCALE_NET_INFO_SIGNAL]        = { "Signal",         "Сигнал" },
    [LOCALE_NET_INFO_IP]            = { "IP",             "IP" },
    [LOCALE_NET_INFO_SUBNET]        = { "Subnet",         "Маска" },
    [LOCALE_NET_INFO_GATEWAY]       = { "Gateway",        "Шлюз" },
    [LOCALE_NET_INFO_DNS1]          = { "DNS1",           "DNS1" },
    [LOCALE_NET_INFO_DNS2]          = { "DNS2",           "DNS2" },
    [LOCALE_ACCOUNT_LOGIN_PROMPT] = { "X: login (QR)", "X: войти (QR)" },
    [LOCALE_ACCOUNT_LOGOUT_PROMPT] = { "[]: logout", "[]: выйти" },
    [LOCALE_MENU_EQ]        = { "Equalizer", "Эквалайзер" },
    [LOCALE_MENU_WAVE]      = { "My wave", "Моя волна" },
    [LOCALE_EQ_TITLE]       = { "Equalizer", "Эквалайзер" },
    [LOCALE_EQ_PRESET]      = { "Profile", "Профиль" },
    [LOCALE_EQ_EDIT_PROMPT] = { "Up/Down: band Left/Right: dB", "Вверх/вниз: полоса Влево/вправо: дБ" },
    [LOCALE_EQ_OFF]       = { "Off", "Выкл" },
    [LOCALE_EQ_ROCK]      = { "Rock", "Рок" },
    [LOCALE_EQ_POP]       = { "Pop", "Поп" },
    [LOCALE_EQ_JAZZ]      = { "Jazz", "Джаз" },
    [LOCALE_EQ_CLASSICAL] = { "Classical", "Классика" },
    [LOCALE_EQ_BASS]      = { "Bass", "Бас" },
    [LOCALE_EQ_TREBLE]    = { "Treble", "Высокие" },
    [LOCALE_EQ_VOCAL]     = { "Vocal", "Вокал" },
    [LOCALE_EQ_CUSTOM]    = { "Custom", "Свой" },
    [LOCALE_CAROUSEL_TITLE] = { "Waves", "Волны" },
    [LOCALE_TRACK_WAVE]   = { "Track wave", "Волна по треку" },
    [LOCALE_MENU_SEARCH]   = { "Search", "Поиск" },
    [LOCALE_SCREEN_SEARCH] = { "Search", "Поиск" },
    [LOCALE_MENU_HELP]   = { "Help", "Помощь" },
    [LOCALE_SCREEN_HELP] = { "Help", "Помощь" },
    [LOCALE_HELP_SELECT] = { "Select", "Выбрать" },
    [LOCALE_HELP_BACK] = { "Back", "Назад" },
    [LOCALE_HELP_PLAY_PAUSE] = { "Play / pause", "Играть / пауза" },
    [LOCALE_HELP_SHUFFLE] = { "Shuffle", "Перемешать" },
    [LOCALE_HELP_LIKE] = { "Like", "Лайк" },
    [LOCALE_HELP_SEEK] = { "Track; hold to seek", "Трек; удерживать для перемотки" },
    [LOCALE_HELP_NOTE] = { "Next EQ preset", "Следующий профиль EQ" },
    [LOCALE_MENU_MEMORY] = { "Memory", "Память" },
    [LOCALE_SCREEN_MEMORY] = { "Memory", "Память" },
    [LOCALE_LOGIN_TITLE]        = { "Yandex login", "Вход в Яндекс" },
    [LOCALE_LOGIN_REQUEST]      = { "Requesting login code...", "Запрос кода..." },
    [LOCALE_LOGIN_OPEN]         = { "On your phone open:", "На телефоне открой:" },
    [LOCALE_LOGIN_ENTER_CODE]   = { "and enter the code:", "и введи код:" },
    [LOCALE_LOGIN_LEFT]         = { "Left: %d sec. Waiting... (try %d)", "Осталось: %d сек. Жду... (попытка %d)" },
    [LOCALE_LOGIN_OK]           = { "Login ok!", "Вход выполнен!" },
    [LOCALE_LOGIN_RETRY_PROMPT] = { "X: retry", "X: повтор" },
    [LOCALE_LOGIN_QR_SCAN]      = { "Scan the QR with your phone", "Отсканируй QR телефоном" },
    [LOCALE_LOGIN_QR_CONFIRM]   = { "and confirm the Yandex login", "и подтверди вход в Яндекс" },
    [LOCALE_LOGIN_QR_REQUEST]   = { "Getting QR from Yandex ID...", "Получаю QR от Яндекс ID..." },
    [LOCALE_LOGIN_QR_LEFT]      = { "QR refresh in %d s (check %d)", "Обновление QR: %d с (проверка %d)" },
    [LOCALE_LOGIN_TO_CODE]      = { "Triangle: login by code", "Треугольник: вход по коду" },
    [LOCALE_LOGIN_TO_QR]        = { "Triangle: login by QR", "Треугольник: вход по QR" },

    // Lyrics & new sections
    [LOCALE_MENU_LYRICS]        = { "Lyrics", "Тексты песен" },
    [LOCALE_LYRICS_MODE_ON]     = { "On (X)", "Вкл (кнопка X)" },
    [LOCALE_LYRICS_MODE_ALWAYS] = { "Always", "Всегда" },
    [LOCALE_LYRICS_TITLE]       = { "Lyrics", "Текст песни" },
    [LOCALE_LYRICS_LOADING]     = { "Loading lyrics...", "Загрузка текста..." },
    [LOCALE_LYRICS_NOT_FOUND]   = { "No lyrics found", "Текст не найден" },
    [LOCALE_HELP_LYRICS]        = { "Lyrics (in player)", "Текст песни (в плеере)" },
    [LOCALE_HELP_WAVES]         = { "Track waves (in player)", "Волны по треку (в плеере)" },

    [LOCALE_MENU_DISCOVER]      = { "Discover", "Обзор" },
    [LOCALE_SCREEN_DISCOVER]    = { "Discover", "Обзор" },
    [LOCALE_TAB_FOR_YOU]        = { "For you", "Для вас" },
    [LOCALE_TAB_CHART]          = { "Chart", "Чарт" },
    [LOCALE_TAB_NEW_RELEASES]   = { "New", "Новинки" },
    [LOCALE_TAB_EDITORIAL]      = { "Mixes", "Подборки" },

    [LOCALE_SCREEN_WAVES]       = { "Waves", "Волны" },
    [LOCALE_TAB_GENRES]         = { "Genres", "Жанры" },
    [LOCALE_TAB_FAV_WAVES]      = { "Favorites", "Избранные" },
    [LOCALE_WAVES_FAV_EMPTY]    = { "No favorite waves. Press Triangle on any wave.", "Нет избранных волн. Нажми Треугольник на любой волне." },
    [LOCALE_WAVES_HINT]         = { "X: play  /\\: favorite  L/R: tab", "X: играть  /\\: в избранное  L/R: вкладка" },

    [LOCALE_MENU_LYUDSKOE]      = { "LYUDSKOE", "ЛЮДСКОЕ" },
    [LOCALE_SCREEN_LYUDSKOE]    = { "LYUDSKOE (Uncensored)", "ЛЮДСКОЕ (Без цензуры)" },
    [LOCALE_LYUDSKOE_PAGE]      = { "Page", "Стр." },
    [LOCALE_LYUDSKOE_SHUFFLE_HINT] = { "[]: random mix  L/R: page", "[]: случайный микс  L/R: стр." },

    [LOCALE_MENU_DOWNLOADS]     = { "Downloads", "Скачанные" },
    [LOCALE_SCREEN_DOWNLOADS]   = { "Downloads (Offline)", "Скачанные (Офлайн)" },
    [LOCALE_DOWNLOADS_HINT]     = { "X: play  []: shuffle  /\\: delete", "X: играть  []: перемешать  /\\: удалить" },
    [LOCALE_DOWNLOADS_EMPTY]    = { "No cached tracks yet", "Скачанных треков пока нет" },

    [LOCALE_MENU_ABOUT]         = { "Authors", "Авторы" },
    [LOCALE_SCREEN_ABOUT]       = { "Authors", "Авторы" },
    [LOCALE_ABOUT_MOD_ROLE]     = { "Development & LYUDSKOE", "Разработка и мод ЛЮДСКОЕ" },
    [LOCALE_ABOUT_MOD_DESC1]    = { "", "" },
    [LOCALE_ABOUT_MOD_DESC2]    = { "", "" },
    [LOCALE_ABOUT_ORIG_ROLE]    = { "Project creator", "Создатель проекта" },
    [LOCALE_ABOUT_ORIG_DESC1]   = { "", "" },
    [LOCALE_ABOUT_ORIG_DESC2]   = { "", "" },
};

static LocaleLang s_current_lang = LOCALE_LANG_EN;

static LocaleLang lang_code_to_enum(const char *lang_code)
{
    if (!lang_code) {
        return LOCALE_LANG_EN;
    }
    
    if (strcmp(lang_code, "ru") == 0 || strcmp(lang_code, "RU") == 0) {
        return LOCALE_LANG_RU;
    }
    
    // Default to English
    return LOCALE_LANG_EN;
}

int locale_init(const char *lang_code)
{
    s_current_lang = lang_code_to_enum(lang_code);
    logLine("locale: initialized with lang=%s (enum=%d)\n", 
            lang_code ? lang_code : "en", (int)s_current_lang);
    return 0;
}

void locale_shutdown(void)
{
    logLine("locale: shutdown\n");
}

const char *locale_get(LocaleKey key)
{
    if (key < 0 || key >= LOCALE_COUNT) {
        logLine("locale: invalid key %d\n", (int)key);
        return "?";
    }
    
    const char *str = s_locale_strings[key][s_current_lang];
    if (!str || str[0] == '\0') {
        if (s_current_lang != LOCALE_LANG_EN) {
            str = s_locale_strings[key][LOCALE_LANG_EN];
        }
        if (!str || str[0] == '\0') {
            return "?";
        }
    }
    
    return str;
}

LocaleLang locale_get_current_lang(void)
{
    return s_current_lang;
}

int locale_set_lang(const char *lang_code)
{
    s_current_lang = lang_code_to_enum(lang_code);
    logLine("locale: language changed to %s\n", lang_code ? lang_code : "en");
    return 0;
}
