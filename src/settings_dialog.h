#pragma once

enum SettingsTab {
    ST_General = 0,
    ST_Notifications,
    ST_AfterCapture,
    ST_Paths,
    ST_Image,
    ST_Capture,
    ST_Recorder,
    ST_Hotkeys,
};

void OpenSettingsDialog(SettingsTab initialTab = ST_General);
bool SettingsDialogTryCaptureKey(unsigned mods, unsigned vk);
void SettingsDialogRefresh();
