#pragma once

#include "adblock.h"
#include "app_config.h"
#include "database.h"
#include "lethe_manager.h"

#include <functional>
#include <webkit2/webkit2.h>

namespace titan {

struct InternalPageContext {
    BrowserConfig* config = nullptr;
    Database* db = nullptr;
    LetheManager* lethe = nullptr;
    AdblockEngine* adblock = nullptr;
    std::function<void()> on_config_changed;
    std::function<void()> on_clear_data;
};

// Register the custom `titan://` URI scheme on a WebKitWebContext.
void register_titan_scheme(WebKitWebContext* context, InternalPageContext* ctx);

} // namespace titan

