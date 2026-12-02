#pragma once
// TASK-135 performance HUD, shown or hidden while the game runs: F3 (window.cpp, read without the window's focus so it works with a
// headset on) flips this flag; the backend creates the HUD on its first show and draws it only while the flag is set. GT4_HW_HUD=1
// starts with it shown.

#include <atomic>

namespace gt4::perf_hud {

inline std::atomic<bool> visible{false};

}  // namespace gt4::perf_hud
