
#ifndef COLIBRI_EVENTS_H
#define COLIBRI_EVENTS_H

#include "colibri-sdk/colibri-events.h"

int events_publish_isr(event_t event, int64_t value);

/* Ends every subscription of the callback. */
void events_unsubscribe_all(event_callback callback);

#endif
