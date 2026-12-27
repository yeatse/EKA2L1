// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace eka2l1::desktop {
    class guest_activity {
        void *token_ = nullptr;

    public:
        guest_activity() = default;
        ~guest_activity() { set_active(false); }
        guest_activity(const guest_activity &) = delete;
        guest_activity &operator=(const guest_activity &) = delete;

        void set_active(bool active);
    };
}
