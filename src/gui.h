// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_GUI_H
#define XJ380LAYER_GUI_H

#include <stdint.h>
#include <stddef.h>
struct guest;
struct gui;

int64_t gui_call(struct guest *, uint64_t, const uint64_t[6]);
void gui_poll(struct guest *);
void gui_close(struct guest *, int fork_child);
int gui_clipboard_offer(struct guest *, const char *text, size_t size);
void gui_clipboard_clear(struct guest *);

#endif
