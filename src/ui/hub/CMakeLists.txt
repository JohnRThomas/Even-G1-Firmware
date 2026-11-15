target_sources(app PRIVATE
  hub.c
  hub_draw.c
  hub_question.c
  hub_sync.c
)
target_sources_ifdef(CONFIG_HUB_G2_METRICS app PRIVATE hub_g2_metrics.c)
