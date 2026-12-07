#pragma once

#include <usylibpp/ui/flow.hpp>

namespace capusy::ui {

#if defined(_WIN32) && defined(USYLIBPP_ENABLE_UI)
using usylibpp::ui::BasicFlow;
using usylibpp::ui::Flow;
#endif
using usylibpp::ui::FlowItem;
using usylibpp::ui::FlowPlacement;
using usylibpp::ui::FlowResult;
using usylibpp::ui::flow_layout;
using usylibpp::ui::flow_layout_into;

} // namespace capusy::ui
