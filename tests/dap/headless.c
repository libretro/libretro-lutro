// Minimal headless libretro frontend used by the debugger tests.
// Loads a core, loads content, and runs frames without video or audio output.
//
//   headless <core> <content> [frames]
//
// frames defaults to 0, which runs until the core asks to shut down.

#include <libretro.h>

#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

static int shutdown_requested = 0;
static retro_frame_time_callback_t frame_time_cb = NULL;

static void log_printf(enum retro_log_level level, const char *fmt, ...)
{
   va_list va;
   (void)level;
   va_start(va, fmt);
   vfprintf(stderr, fmt, va);
   va_end(va);
}

static retro_time_t get_time_usec(void)
{
   struct timeval tv;
   gettimeofday(&tv, NULL);
   return (retro_time_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

static bool environment(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
         ((struct retro_log_callback *)data)->log = log_printf;
         return true;
      case RETRO_ENVIRONMENT_GET_PERF_INTERFACE:
      {
         struct retro_perf_callback *perf = data;
         memset(perf, 0, sizeof(*perf));
         perf->get_time_usec = get_time_usec;
         return true;
      }
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
      case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
      case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
      case RETRO_ENVIRONMENT_SET_AUDIO_CALLBACK:
      case RETRO_ENVIRONMENT_SET_VARIABLES:
         return true;
      case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK:
         frame_time_cb = ((struct retro_frame_time_callback *)data)->callback;
         return true;
      case RETRO_ENVIRONMENT_GET_VARIABLE:
         // no core options: the tests configure the core through environment variables
         ((struct retro_variable *)data)->value = NULL;
         return false;
      case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
         *(bool *)data = false;
         return true;
      case RETRO_ENVIRONMENT_SHUTDOWN:
         shutdown_requested = 1;
         return true;
      default:
         return false;
   }
}

static void video_refresh(const void *data, unsigned w, unsigned h, size_t pitch) { (void)data; (void)w; (void)h; (void)pitch; }
static void audio_sample(int16_t l, int16_t r) { (void)l; (void)r; }
static size_t audio_batch(const int16_t *data, size_t frames) { (void)data; return frames; }
static void input_poll(void) { }
static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id) { (void)port; (void)device; (void)index; (void)id; return 0; }

#define LOAD(sym) do { *(void **)&sym = dlsym(lib, #sym); if (!sym) { fprintf(stderr, "missing %s\n", #sym); return 1; } } while (0)

int main(int argc, char **argv)
{
   void (*retro_set_environment)(retro_environment_t);
   void (*retro_set_video_refresh)(retro_video_refresh_t);
   void (*retro_set_audio_sample)(retro_audio_sample_t);
   void (*retro_set_audio_sample_batch)(retro_audio_sample_batch_t);
   void (*retro_set_input_poll)(retro_input_poll_t);
   void (*retro_set_input_state)(retro_input_state_t);
   void (*retro_init)(void);
   void (*retro_deinit)(void);
   bool (*retro_load_game)(const struct retro_game_info *);
   void (*retro_unload_game)(void);
   void (*retro_run)(void);
   struct retro_game_info info;
   long frames = 0, i;
   void *lib;

   if (argc < 3)
   {
      fprintf(stderr, "usage: %s <core> <content> [frames]\n", argv[0]);
      return 2;
   }
   if (argc > 3)
      frames = atol(argv[3]);

   lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib)
   {
      fprintf(stderr, "%s\n", dlerror());
      return 1;
   }
   LOAD(retro_set_environment);
   LOAD(retro_set_video_refresh);
   LOAD(retro_set_audio_sample);
   LOAD(retro_set_audio_sample_batch);
   LOAD(retro_set_input_poll);
   LOAD(retro_set_input_state);
   LOAD(retro_init);
   LOAD(retro_deinit);
   LOAD(retro_load_game);
   LOAD(retro_unload_game);
   LOAD(retro_run);

   retro_set_environment(environment);
   retro_set_video_refresh(video_refresh);
   retro_set_audio_sample(audio_sample);
   retro_set_audio_sample_batch(audio_batch);
   retro_set_input_poll(input_poll);
   retro_set_input_state(input_state);
   retro_init();

   memset(&info, 0, sizeof(info));
   info.path = argv[2];
   if (!retro_load_game(&info))
   {
      fprintf(stderr, "failed to load %s\n", argv[2]);
      retro_deinit();
      return 1;
   }

   for (i = 0; !shutdown_requested && (frames == 0 || i < frames); i++)
   {
      if (frame_time_cb)
         frame_time_cb(16667);
      retro_run();
      usleep(1000);
   }

   retro_unload_game();
   retro_deinit();
   dlclose(lib);
   return 0;
}
