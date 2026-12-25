// Host stub — only the helper app_alarm.cpp uses.
#pragma once
typedef const char *(*app_ui_text_fn)(int i, void *ud);      // app_large.h's row providers
typedef unsigned short (*app_ui_color_fn)(int i, void *ud);
int app_ui_title(const char *text, unsigned short accent, const char *right);
