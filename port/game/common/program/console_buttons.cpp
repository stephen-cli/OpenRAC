// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The console's confirm button (openrac/console_buttons.h).

#include "openrac/console_buttons.h"

#if defined(__lv2ppu__)
#include <sysutil/sysutil.h>
#endif

int openrac_console_confirm_button(void) {
#if defined(__lv2ppu__)
    static int button = OPENRAC_CONFIRM_NONE;
    if (button == OPENRAC_CONFIRM_NONE) {
        // 0 is Circle, 1 Cross; a system that does not answer is taken as Cross, the default.
        s32 assign = 1;
        if (sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_ENTER_BUTTON_ASSIGN, &assign) != 0) {
            assign = 1;
        }
        button = assign == 0 ? OPENRAC_CONFIRM_CIRCLE : OPENRAC_CONFIRM_CROSS;
    }
    return button;
#else
    return OPENRAC_CONFIRM_NONE;
#endif
}
