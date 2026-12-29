#include "app/app.h"

// what the runtime asks of the game; strings must be set, hooks may stay null
const app::GameInfo app::kGame = {
    .title = L"Conker: Live & Reloaded",
    .short_title = L"Conker LR",
    .name = L"Conker LR",
    .log = "conkerlnr",
    .settings = "conkerlnr-settings.toml",
    .splash = L"splash",
    .missing = L"Put the game in the game folder: its disc image (.iso), or default.xbe with its folders beside it.",
    .images = {{"default.xbe", "Conker LR"}},
    .options = {},
    .load = nullptr,
    .save = nullptr,
    .init = nullptr,
    .loaded = nullptr,
    .window = nullptr,
    .message = nullptr,
    .ui = nullptr,
    .pad = nullptr,
    .rumble = nullptr,
};
