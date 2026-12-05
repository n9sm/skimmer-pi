/* headless_test.c — external live-IQ source exercises the normal async engine. */
#include <glib.h>
#include <string.h>
#include "engine/pipeline.h"

int main(void) {
  SkimPipelineConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.mode = SKIM_PIPELINE_MODE_CW;
  cfg.cw_engine = SKIM_CW_ENGINE_V2;
  cfg.chan_bw_hz = 125.0;

  SkimPipeline *p = skim_pipeline_new(&cfg);
  GError *err = NULL;
  g_assert_true(skim_pipeline_start_headless(p, &err));
  g_assert_no_error(err);

  /* M=8 is the smallest valid 125 Hz channelizer geometry. Silence is enough
   * here: this gate tests the queue/thread/source lifecycle, not CW quality. */
  float iq[4096 * 2] = { 0 };
  for (guint i = 0; i < 4; i++)
    skim_pipeline_feed_live(p, iq, 4096, 1000.0, 7100000.0);

  g_usleep(100000);
  skim_pipeline_stop(p);
  g_assert_true(skim_pipeline_frames(p) > 0);
  skim_pipeline_free(p);
  g_print("headless live-IQ source: OK\n");
  return 0;
}
