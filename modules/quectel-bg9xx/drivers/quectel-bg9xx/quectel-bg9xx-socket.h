/*
 * Copyright (c) 2020 Analog Life LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef QUECTEL_BG9XX_SOCKET_H
#define QUECTEL_BG9XX_SOCKET_H

#include <zephyr/net/net_if.h>
#include <zephyr/net/socket_offload.h>

/*===========================================================================*/
/* Socket Offload API                                                        */
/*===========================================================================*/

/**
 * @brief Initialize socket offload subsystem
 * 
 * @return 0 on success, negative errno on failure
 */
int modem_socket_offload_init(void);

/**
 * @brief Get network interface
 * 
 * @return Pointer to net_if or NULL if not initialized
 */
struct net_if *modem_socket_get_iface(void);

/**
 * @brief Check if socket offload is ready
 * 
 * @return true if modem is connected and ready for sockets
 */
bool modem_socket_is_ready(void);

/*===========================================================================*/
/* URC Handlers (called from core module)                                    */
/*===========================================================================*/

/**
 * @brief Handle +QIURC: "recv" URC
 */
void modem_socket_on_data_ready(int connect_id);

/**
 * @brief Handle +QIURC: "closed" URC
 */
void modem_socket_on_closed(int connect_id);

#endif /* QUECTEL_BG9XX_SOCKET_H */
