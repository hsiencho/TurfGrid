#ifndef TURF_CLIENT_APP_H
#define TURF_CLIENT_APP_H

#include <stdint.h>

/* Interactive Ncurses Dual-View TUI Mode (Multi-threaded: UI + Network/Heartbeat) */
int run_interactive_ui(const char *host, int port, const char *player_name, uint8_t pref_team);

/* High-Concurrency Multi-Threaded Bot Stress Test Mode (20..2000+ threads) */
int run_stress_test(const char *host, int port, int num_threads, int duration_sec, int delay_ms);

/* Automated Security & Anti-Cheat Integration Test Suite */
int run_security_test(const char *host, int port);

#endif /* TURF_CLIENT_APP_H */
