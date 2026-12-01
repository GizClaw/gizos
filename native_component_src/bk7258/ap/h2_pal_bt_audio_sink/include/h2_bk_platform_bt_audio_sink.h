#ifndef H2_BK_PLATFORM_BT_AUDIO_SINK_H
#define H2_BK_PLATFORM_BT_AUDIO_SINK_H

#include "hal/h2_pal_bt_audio_sink.h"

/** A board-neutral A2DP SBC Sink. Bind after platform boot startup. */
const h2_pal_bt_audio_sink_api_t* h2_bk_platform_bt_audio_sink(void);

#endif
