#pragma once

#include <usylibpp/ui/window_bounds.hpp>

namespace capusy::ui {

using usylibpp::ui::GrabbableSpec;
using usylibpp::ui::WindowRect;
using usylibpp::ui::clamp_rect_to_work_area;
using usylibpp::ui::ensure_rect_on_screen;
using usylibpp::ui::rect_is_grabbable_in;
using usylibpp::ui::scaled_grabbable_spec;
#if defined(_WIN32) && defined(USYLIBPP_ENABLE_UI)
using usylibpp::ui::ensure_window_on_screen;
#endif

} // namespace capusy::ui
