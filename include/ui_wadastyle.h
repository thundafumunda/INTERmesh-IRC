#pragma once
#include <Arduino.h>
#include "app_config.h"
#include "tdeck_hw.h"
#include "reticulum_transport.h"

void uiInit(AppConfig* cfg);
void uiTick(const GpsStatus& gps, float batVolts, int batPct);
void uiToast(const char* text);
void uiForceRedraw();
void uiMaybeShowWizard();
void intermeshRetryRadios(); // defined in main.cpp (safe-mode Retry button)
