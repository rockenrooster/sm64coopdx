#ifndef VERSION_H
#define VERSION_H

#define SM64COOPDX_VERSION "v1.5.1"

// internal version
#define VERSION_TEXT "v"
#define VERSION_NUMBER 42
#define MINOR_VERSION_NUMBER 1

#define VERSION_OFFSET 37 // difference from old versioning system

#if defined(VERSION_JP)
#define VERSION_REGION "JP"
#elif defined(VERSION_EU)
#define VERSION_REGION "EU"
#elif defined(VERSION_SH)
#define VERSION_REGION "SH"
#else
#define VERSION_REGION "US"
#endif

#ifdef DEVELOPMENT
#define GAME_NAME "sm64coopdx-dev"
#define WINDOW_NAME "Super Mario 64 Coop Deluxe (DEV)"
#elif !defined(VERSION_US)
#define GAME_NAME "sm64coopdx-intl"
#define WINDOW_NAME "Super Mario 64 Coop Deluxe (INTL)"
#else
#ifdef __ANDROID__
#define GAME_NAME "sm64coop-android"
#else
#define GAME_NAME "sm64coopdx"
#endif
#define WINDOW_NAME "Super Mario 64 Coop Deluxe"
#endif

#define MAX_VERSION_LENGTH 128

const char* get_version(void);
// Git commit the binary was built from (e.g. "5d2fc681a" or "5d2fc681a-dirty").
// Display only - network compatibility still uses get_version().
const char* get_build_id(void);
#ifdef COMPILE_TIME
const char* get_version_with_build_date(void);
#endif

#endif
