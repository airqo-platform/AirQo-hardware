// Default settings for the sample. To use your own without committing them,
// copy this file to config.h (ignored by git) and edit that copy: the sketch
// uses config.h when it exists, and this file otherwise.
//
// The server and token can also be changed on the board over USB serial
// (server <url>, token <token>); those values are kept across restarts.

// beacon-api as the board reaches it: the computer's address on the same
// network when running beacon-api locally, e.g. "http://192.168.1.20:8000".
#define DEFAULT_API_BASE "http://192.168.1.20:8000"

// The organisation token beacon-api checks on /firmware/download (its ORG_TOKEN setting).
#define DEFAULT_ORG_TOKEN "replace-with-your-org-token"

// Which firmware the board follows: the latest record of this firmware type.
#define TRACK_TYPE "beta"

// Only versions whose name starts with this are installed, so the board never
// installs firmware made for other devices that shares the same type.
#define VERSION_PREFIX "esp32-ota-sample-"

// Optional: the Preferences namespace that keeps Wi-Fi and the other settings on the board.
// #define PREFS_NAMESPACE "beacon-ota"
