target_sources(app PRIVATE
  display_thread.c
  input.c
  screen_dispatch.c
  screen_task.c
  sys_menu.c
  sys_pages.c
)

add_subdirectory(gui)
add_subdirectory(hub)
add_subdirectory(screens)
