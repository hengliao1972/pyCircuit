from __future__ import annotations

DEFAULT_PARAMS = {
    "depth": 64,
    "data_width": 32,
    "addr_width": 6,
}

TB_PRESETS = {
    "smoke": {"timeout": 64, "finish": 12},
    "nightly": {"timeout": 256, "finish": 14},
}

SIM_TIER = "normal"
