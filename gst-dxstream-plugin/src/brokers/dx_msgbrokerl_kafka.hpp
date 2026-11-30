/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#ifndef __DX_MSGBROKERL_KAFKA_H__
#define __DX_MSGBROKERL_KAFKA_H__

#include "gst-dxmsgbroker.hpp"

DxMsg_Bal_Handle_t dxmsg_bal_connect_kafka(char *conn_info, char *cfg_file);
DxMsg_Bal_Error_t dxmsg_bal_send_kafka(DxMsg_Bal_Handle_t handle, const char *topic,
                                       const void *payload, int payload_len);
DxMsg_Bal_Error_t dxmsg_bal_disconnect_kafka(DxMsg_Bal_Handle_t handle);

#endif /* __DX_MSGBROKERL_KAFKA_H__ */