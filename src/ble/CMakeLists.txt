# SPDX-License-Identifier: Apache-2.0

target_sources(app PRIVATE
  ble_nus.c
  ble_ancs.c
  ble_proto.c
  smp_bt.c
  hci_cmd_timeout.c
  bt_conn_security.c
  phone_silence.c
)
