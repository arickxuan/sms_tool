/*
 * smsmo - sms_tool with a built-in monitor subcommand
 * Copyright 2026. Licensed under Apache-2.0 (see LICENSE-2.0.txt).
 *
 * Public API shared between the CLI core (smsmo.c) and monitor.c.
 */
#ifndef SMSMO_H
#define SMSMO_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- global settings, filled in by main() from command line options ---- */
extern const char *smsmo_dev;
extern const char *smsmo_storage;
extern const char *smsmo_dateformat;
extern unsigned int smsmo_reply_timeout;

/* serial streams, valid between smsmo_serial_open()/close() */
extern FILE *smsmo_pf;   /* write side */
extern FILE *smsmo_pfi;  /* read side  */

/* ---- serial helpers exported from smsmo.c ---- */
int  smsmo_serial_open(int baudrate);
void smsmo_serial_close(void);
void smsmo_reply_alarm(unsigned int def);
int  smsmo_startswith(const char *prefix, const char *str);
int  smsmo_char_to_hex(char c);

/* ---- commands, results written to `out` ---- */
int smsmo_cmd_status(FILE *out);
int smsmo_cmd_recv(FILE *out, int jsonoutput, int rawoutput);
int smsmo_cmd_delete(FILE *out, const char *arg);

/* JSON string escaping (writes into out, no quotes) */
void smsmo_json_escape(FILE *out, const char *s);

/* ---- monitor entry point (monitor.c) ---- */
int smsmo_monitor(int baudrate, const char *conffile);

#ifdef __cplusplus
}
#endif

#endif /* SMSMO_H */
