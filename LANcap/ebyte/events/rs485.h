/* The wallpad's RS485 bus on a serial port of the board (user 2026-12-10: an RS485 module on VCC, GND, TXD, RXD; the
 * bus protocol as the pads already speak it). See rs485.c for the pad lines. */
#ifndef EV_RS485_H
#define EV_RS485_H
#include <stddef.h>

struct conn;

void rs485_init(void);
int rs485_on(void);       /* RSBUS=1 and a device named */
int rs485_fd(void);       /* the serial port, -1 = not open */
void rs485_readable(void);
void rs485_tick(void);    /* every turn of the main loop (cheap) */
int rs485_wait_ms(void);  /* -1 = nothing pending; else how long the main loop may sleep at most */
int rs485_cmd(struct conn *c, const char *s, size_t n);   /* 1 = the line was RS|... */
void rs485_status(char *o, size_t n);
void rs485_quit(void);

#endif
