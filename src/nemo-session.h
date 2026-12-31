/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "nemo-application.h"

void     nemo_session_add_window (NemoWindow      *window);
void     nemo_session_queue_save (void);
void     nemo_session_init       (GApplication    *app);
void     nemo_session_stop       (void);
gboolean nemo_session_restore    (NemoApplication *application);
