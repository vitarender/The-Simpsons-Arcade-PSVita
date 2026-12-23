/*
 * UIAlertView / UIActionSheet overlay presenter interface.
 */
#ifndef ALERT_H
#define ALERT_H

#include "input.h"

void alert_overlay_draw(void);
int alert_overlay_active(void);
void alert_overlay_input(const input_state *in);

#endif
