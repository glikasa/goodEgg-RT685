

#include "app_events.h"

/**
 * Define the master application event channel.
 * Any observer listening to this channel gets notified of ALL events.
 */
ZBUS_CHAN_DEFINE(app_event_chan,
                 app_event_t,
                 NULL, 
                 NULL, 
                 ZBUS_OBSERVERS(EMPTY), //observers register themselves statically
                 ZBUS_MSG_INIT(0)
);
