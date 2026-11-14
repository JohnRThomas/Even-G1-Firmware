target_sources(app PRIVATE
  g1_bridge.c
  service.c
  svc_app_sync.c
  svc_case.c
  svc_dashboard.c
  svc_dashboard_ext.c
  svc_devcfg.c
  svc_even_ai.c
  svc_evenhub.c
  svc_file.c
  svc_file_export.c
  svc_logger.c
  svc_menu.c
  svc_module.c
  svc_navigation.c
  svc_notification.c
  svc_onboarding.c
  svc_ota.c
  svc_quicklist.c
  svc_stub.c
  svc_sync_info.c
  svc_teleprompter.c
  svc_tracepoint.c
  svc_translate.c
)

# struct g2_service entries (G2_SERVICE_DEFINE, service.h) in flash
zephyr_linker_sources(SECTIONS g2_service.ld)
