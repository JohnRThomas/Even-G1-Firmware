target_sources(app PRIVATE
  nav_art.c
  pb_limit.c
  service.c
  speech_art.c
  svc_app_sync.c
  svc_case.c
  svc_dashboard.c
  svc_dashboard_ext.c
  svc_devcfg.c
  svc_even_ai.c
  svc_evenhub.c
  svc_file.c
  svc_file_export.c
  svc_health.c
  svc_lists.c
  svc_logger.c
  svc_module.c
  svc_navigation.c
  svc_note.c
  svc_notification.c
  svc_onboarding.c
  svc_ota.c
  svc_ring.c
  svc_settings.c
  svc_speech.c
  svc_teleprompter.c
  svc_terminal.c
  svc_tracepoint.c
)

# struct g2_service entries (G2_SERVICE_DEFINE, service.h) in flash
zephyr_linker_sources(SECTIONS g2_service.ld)
