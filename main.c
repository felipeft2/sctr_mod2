#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "config.h"
#include "pcap_thread.h"
#include "system_context.h"

static systemContext ctx;

static void on_signal(int sig){
    (void)sig;
    atomic_store(&ctx.running, false);   // lock-free atomic: signal-safe
}

#ifdef SCTR_UI
#include <SDL2/SDL.h>
#include "microui.h"
#include "renderer.h"
#include "ui.h"

static const char button_map[256] = {
  [ SDL_BUTTON_LEFT   & 0xff ] =  MU_MOUSE_LEFT,
  [ SDL_BUTTON_RIGHT  & 0xff ] =  MU_MOUSE_RIGHT,
  [ SDL_BUTTON_MIDDLE & 0xff ] =  MU_MOUSE_MIDDLE,
};

static const char key_map[256] = {
  [ SDLK_LSHIFT       & 0xff ] = MU_KEY_SHIFT,
  [ SDLK_RSHIFT       & 0xff ] = MU_KEY_SHIFT,
  [ SDLK_LCTRL        & 0xff ] = MU_KEY_CTRL,
  [ SDLK_RCTRL        & 0xff ] = MU_KEY_CTRL,
  [ SDLK_LALT         & 0xff ] = MU_KEY_ALT,
  [ SDLK_RALT         & 0xff ] = MU_KEY_ALT,
  [ SDLK_RETURN       & 0xff ] = MU_KEY_RETURN,
  [ SDLK_BACKSPACE    & 0xff ] = MU_KEY_BACKSPACE,
};

static int text_width(mu_Font font, const char *text, int len) {
  (void)font;
  if (len == -1) { len = (int)strlen(text); }
  return r_get_text_width(text, len);
}

static int text_height(mu_Font font) {
  (void)font;
  return r_get_text_height();
}

static void handle_event(mu_Context* ui, const SDL_Event* e){
  switch (e->type) {
    case SDL_QUIT: atomic_store(&ctx.running, false); break;
    case SDL_WINDOWEVENT:
      if (e->window.event == SDL_WINDOWEVENT_SIZE_CHANGED) { r_resize(); }
      break;
    case SDL_MOUSEMOTION: mu_input_mousemove(ui, e->motion.x, e->motion.y); break;
    case SDL_MOUSEWHEEL: mu_input_scroll(ui, 0, e->wheel.y * -30); break;
    case SDL_TEXTINPUT: mu_input_text(ui, e->text.text); break;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
      int b = button_map[e->button.button & 0xff];
      if (b && e->type == SDL_MOUSEBUTTONDOWN) { mu_input_mousedown(ui, e->button.x, e->button.y, b); }
      if (b && e->type ==   SDL_MOUSEBUTTONUP) { mu_input_mouseup(ui, e->button.x, e->button.y, b);   }
      break;
    }
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
      int c = key_map[e->key.keysym.sym & 0xff];
      if (c && e->type == SDL_KEYDOWN) { mu_input_keydown(ui, c); }
      if (c && e->type ==   SDL_KEYUP) { mu_input_keyup(ui, c);   }
      break;
    }
  }
}

static void render(mu_Context* ui){
  r_clear(mu_color(90, 95, 100, 255));
  mu_Command *cmd = NULL;
  while (mu_next_command(ui, &cmd)) {
    switch (cmd->type) {
      case MU_COMMAND_TEXT: r_draw_text(cmd->text.str, cmd->text.pos, cmd->text.color); break;
      case MU_COMMAND_RECT: r_draw_rect(cmd->rect.rect, cmd->rect.color); break;
      case MU_COMMAND_ICON: r_draw_icon(cmd->icon.id, cmd->icon.rect, cmd->icon.color); break;
      case MU_COMMAND_CLIP: r_set_clip_rect(cmd->clip.rect); break;
    }
  }
  r_present();
}

// SDL and OpenGL must run on the main thread, so the UI loop lives here and
// the relay runs in the pcap thread.
static int run_ui(void){
  if (SDL_Init(SDL_INIT_VIDEO) != 0) {
    fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
    return -1;
  }
  r_init();

  mu_Context* ui = malloc(sizeof(mu_Context));
  if (ui == NULL) { SDL_Quit(); return -1; }
  mu_init(ui);
  ui->text_width = text_width;
  ui->text_height = text_height;

  while (atomic_load(&ctx.running)) {
    SDL_Event e;
    // Redraw at least every 100 ms so counters update without input.
    if (SDL_WaitEventTimeout(&e, 100)) {
      do { handle_event(ui, &e); } while (SDL_PollEvent(&e));
    }
    int w, h;
    r_get_size(&w, &h);
    mu_begin(ui);
    sctr_ui(ui, &ctx, w, h);
    mu_end(ui);
    render(ui);
  }

  free(ui);
  SDL_Quit();
  return 0;
}
#endif

int main(int argc, char** argv){
    pthread_t thread_pcap;
    if(argc > 2){
        fprintf(stderr, "usage: %s [config.json]\n", argv[0]);
        return EXIT_FAILURE;
    }
    system_context_init(&ctx);

    // Before the pcap thread starts, so no worker sees a half-loaded table.
    // A bad file is logged and the relay runs on defaults (see config.h).
    if(argc == 2)
        load_config(&ctx, argv[1]);
    else
        LOGC("no config file given: every MCU uses the built-in defaults");

    struct sigaction sa = { .sa_handler = on_signal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int rc = pthread_create(&thread_pcap, NULL, pcap_thread, &ctx);
    if(rc != 0){
        fprintf(stderr, "pthread_create: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }
    fprintf(stderr, "Created pcap thread\n");

#ifdef SCTR_UI
    if(run_ui() != 0)
        atomic_store(&ctx.running, false);
#endif

    void* status = NULL;
    pthread_join(thread_pcap, &status);
    system_context_destroy(&ctx);
    return status == NULL ? EXIT_SUCCESS : EXIT_FAILURE;
}
