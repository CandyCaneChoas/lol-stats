#pragma once
// The dashboard UI (dashboard.cpp), drawn with Dear ImGui every frame.
void dashboardInit();                       // fonts, style, saved look settings
void dashboardFrame();                      // draws one frame into the whole window
bool dashboardCloseToTray();                // the "keep running in the tray" setting
void dashboardToggleOverlay();              // tray menu
bool dashboardOverlayOn();
