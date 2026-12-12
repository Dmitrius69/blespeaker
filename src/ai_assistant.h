#pragma once

void aiInit();
void aiRequest(const char* reason = nullptr);
void aiCancel();
bool aiIsBusy();
