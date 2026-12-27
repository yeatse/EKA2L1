// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#include <qt/guest_activity.h>

namespace eka2l1::desktop {
    void guest_activity::set_active(bool active) {
        if (active == (token_ != nullptr)) {
            return;
        }
        NSProcessInfo *process = [NSProcessInfo processInfo];
        if (active) {
            // App Nap coalesces millisecond guest timer wakeups when the window is covered.
            id activity = [process beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                    reason:@"Running a Symbian application"];
            token_ = (__bridge_retained void *)activity;
        } else {
            [process endActivity:(__bridge_transfer id)token_];
            token_ = nullptr;
        }
    }
}
