#ifndef SCTR_UI_H
#define SCTR_UI_H

#include "microui.h"
#include "system_context.h"

// Builds one frame of the status interface. Call between mu_begin/mu_end.
// The panes are tiled over the whole width x height window and pinned there:
// they can't be moved, resized or closed.
void sctr_ui(mu_Context* ui, systemContext* ctx, int width, int height);

#endif
