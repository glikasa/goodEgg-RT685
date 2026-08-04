/*
 * Copyright (c) 2020 Analog Life LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/socket_offload.h>

#include "quectel-bg9xx-socket.h"
#include "quectel-bg9xx.h"

#define DT_DRV_COMPAT quectel_bg9xx

LOG_MODULE_REGISTER(modem_socket, CONFIG_MODEM_LOG_LEVEL);

/*===========================================================================*/
/* Forward Declarations                                                      */
/*===========================================================================*/

static int offload_socket(int family, int type, int proto);
static const struct socket_op_vtable offload_socket_fd_op_vtable;

/*===========================================================================*/
/* Helper Functions                                                          */
/*===========================================================================*/

static inline int digits(int n) {
  int count = 0;
  if (n == 0)
    return 1;
  while (n != 0) {
    n /= 10;
    ++count;
  }
  return count;
}

static inline int find_len(char *data) {
  char buf[10] = {0};
  for (int i = 0; i < 10; i++) {
    if (data[i] == '\r') {
      break;
    }
    buf[i] = data[i];
  }
  return ATOI(buf, 0, "rx_buf");
}

static inline uint32_t hash32(char *str, int len) {
#define HASH_MULTIPLIER 37
  uint32_t h = 0;
  for (int i = 0; i < len; ++i) {
    h = (h * HASH_MULTIPLIER) + str[i];
  }
  return h;
}

static uint8_t *modem_get_mac(const struct device *dev) {
  struct modem_data *data = dev->data;
  uint32_t hash_value;

  data->mac_addr[0] = 0x00;
  data->mac_addr[1] = 0x10;

  /* Use IMEI for MAC address */
  hash_value = hash32(mdata.mdm_imei, strlen(mdata.mdm_imei));
  UNALIGNED_PUT(hash_value, (uint32_t *)(data->mac_addr + 2));

  return data->mac_addr;
}

/*===========================================================================*/
/* Socket Close Helper                                                       */
/*===========================================================================*/

static void socket_close(struct modem_socket *sock) {
  char buf[sizeof("AT+QICLOSE=##")] = {0};

  snprintk(buf, sizeof(buf), "AT+QICLOSE=%d", sock->id);
  modem_cmd_send_sync(buf, MDM_CMD_TIMEOUT);
  modem_socket_put(&mdata.socket_config, sock->sock_fd);
}

/*===========================================================================*/
/* Socket Command Handlers                                                   */
/*===========================================================================*/

/* Handler: +QIOPEN: <connect_id>, <err> */
MODEM_CMD_DEFINE(on_cmd_sockopen) {
  int err = ATOI(argv[1], 0, "sock_err");

  LOG_DBG("+QIOPEN: connect_id=%s, err=%d", argv[0], err);
  modem_cmd_handler_set_error(data, err);
  k_sem_give(&mdata.sem_sock_conn);
  return 0;
}

/* Handler: TX Ready (>) */
MODEM_CMD_DIRECT_DEFINE(on_cmd_tx_ready) {
  k_sem_give(&mdata.sem_tx_ready);
  return len;
}

/* Handler: SEND OK */
MODEM_CMD_DEFINE(on_cmd_send_ok) {
  modem_cmd_handler_set_error(data, 0);
  k_sem_give(&mdata.sem_response);
  return 0;
}

/* Handler: SEND FAIL */
MODEM_CMD_DEFINE(on_cmd_send_fail) {
  LOG_ERR("SEND FAIL");
  mdata.sock_written = 0;
  modem_cmd_handler_set_error(data, -EIO);
  k_sem_give(&mdata.sem_response);
  return 0;
}

/*===========================================================================*/
/* Socket Read Handler                                                       */
/*===========================================================================*/

static int on_cmd_sockread_common(int socket_fd,
                                  struct modem_cmd_handler_data *data,
                                  uint16_t len) {
  struct modem_socket *sock = NULL;
  struct socket_read_data *sock_data;
  int ret, i;
  int socket_data_length;
  int bytes_to_skip;

  if (!len) {
    LOG_ERR("Invalid length");
    return -EAGAIN;
  }

  if (!data->rx_buf) {
    LOG_ERR("No rx_buf");
    return -EINVAL;
  }

  socket_data_length = find_len(data->rx_buf->data);
  if(socket_data_length <= 0) {

      LOG_ERR("Length problem (%d)", socket_data_length);
      return -EAGAIN;
  }

  bytes_to_skip = digits(socket_data_length) + 2 + 4;

  if (net_buf_frags_len(data->rx_buf) < (socket_data_length + bytes_to_skip)) {
    LOG_DBG("Not enough data -- wait");
    return -EAGAIN;
  }

  /* Skip length and CRLF */
  bytes_to_skip = digits(socket_data_length) + 2;
  for (i = 0; i < bytes_to_skip; i++) {
    net_buf_pull_u8(data->rx_buf);
  }

  if (!data->rx_buf->len) {
    data->rx_buf = net_buf_frag_del(NULL, data->rx_buf);
  }

  sock = modem_socket_from_fd(&mdata.socket_config, socket_fd);
  if (!sock) {
    LOG_ERR("Socket not found (%d)", socket_fd);
    ret = -EINVAL;
    goto exit;
  }

  sock_data = (struct socket_read_data *)sock->data;
  if (!sock_data) {
    LOG_ERR("Socket data not found (%d)", socket_fd);
    ret = -EINVAL;
    goto exit;
  }

  ret = net_buf_linearize(sock_data->recv_buf, sock_data->recv_buf_len,
                          data->rx_buf, 0, (uint16_t)socket_data_length);
  data->rx_buf = net_buf_skip(data->rx_buf, ret);
  sock_data->recv_read_len = ret;

  if (ret != socket_data_length) {
    LOG_ERR("Data mismatch: copied=%d, received=%d", ret, socket_data_length);
    ret = -EINVAL;
  }

  exit:
//   (void)modem_socket_packet_size_update(&mdata.socket_config, sock,
//                                         -socket_data_length);
  return ret;
}

/* Handler: +QIRD: <len>\r\n<data> */
MODEM_CMD_DEFINE(on_cmd_sock_readdata) {
  return on_cmd_sockread_common(mdata.sock_fd, data, len);
}

/* Handler for: +QIRD: <total>,<have_read>,<unread> */
MODEM_CMD_DEFINE(on_cmd_sock_read_length){

    struct socket_read_data *sock_data;
    struct modem_socket *sock;

    sock = modem_socket_from_fd(&mdata.socket_config, mdata.sock_fd);
    if(!sock || !sock->data) {

        LOG_ERR("Socket not found");
        return -EINVAL;
    }

    sock_data = (struct socket_read_data *)sock->data;

    /* Parse: +QIRD: <total>,<have_read>,<unread> */
    sock_data->total_receive_length = ATOI(argv[0], 0, "total_receive_length");
    sock_data->have_read_length = ATOI(argv[1], 0, "have_read_length");
    sock_data->unread_length = ATOI(argv[2], 0, "unread_length");

    LOG_INF("QIRD length query: total=%d, read=%d, unread=%d",
            sock_data->total_receive_length,
            sock_data->have_read_length,
            sock_data->unread_length);

    return 0;
}

/*===========================================================================*/
/* Socket URC Handlers (called from core)                                    */
/*===========================================================================*/

void modem_socket_on_data_ready(int connect_id) {

  struct modem_socket *sock;
  sock = modem_socket_from_id(&mdata.socket_config, connect_id);
  if(!sock) {

    LOG_ERR("Socket not found for connectID: %d", connect_id);
    return;
  }

  LOG_INF("Data ready on socket %d (fd=%d)", connect_id, sock->sock_fd);
  modem_socket_packet_size_update(&mdata.socket_config, sock, 1);
  modem_socket_data_ready(&mdata.socket_config, sock);
}

void modem_socket_on_closed(int connect_id) {

  struct modem_socket *sock;
  sock = modem_socket_from_id(&mdata.socket_config, connect_id);
  if(!sock) {
      return;
  }
  LOG_INF("Socket %d closed by remote", connect_id);
  sock->is_connected = false;
}

/*===========================================================================*/
/* Socket Send Implementation                                                */
/*===========================================================================*/

static ssize_t send_socket_data(struct modem_socket *sock,
                                const struct sockaddr *dst_addr,
                                struct modem_cmd *handler_cmds,
                                size_t handler_cmds_len, const char *buf,
                                size_t buf_len, k_timeout_t timeout) {
  int ret;
  char send_buf[sizeof("AT+QISEND=##,####")] = {0};
  char ctrlz = 0x1A;
  if(buf_len > MDM_MAX_DATA_LENGTH) {
      buf_len = MDM_MAX_DATA_LENGTH;
  }

  mdata.sock_written = buf_len;
  snprintk(send_buf, sizeof(send_buf), "AT+QISEND=%d,%ld", sock->id,
           (long)buf_len);

  (void)k_sem_take(&mdata.cmd_handler_data.sem_tx_lock, K_FOREVER);
  k_sem_reset(&mdata.sem_tx_ready);

  ret = modem_cmd_send_nolock(&mctx.iface, &mctx.cmd_handler, NULL, 0U,
                              send_buf, NULL, K_NO_WAIT);
  if (ret < 0) {
    goto exit;
  }

  ret = modem_cmd_handler_update_cmds(&mdata.cmd_handler_data, handler_cmds,
                                      handler_cmds_len, true);
  if (ret < 0) {
    goto exit;
  }

  /* Wait for '>' prompt */
  ret = k_sem_take(&mdata.sem_tx_ready, K_MSEC(5000));
  if (ret < 0) {
    LOG_ERR("Timeout waiting for tx prompt");
    goto exit;
  }

  /* Send data */
  modem_cmd_send_data_nolock(&mctx.iface, buf, buf_len);
  modem_cmd_send_data_nolock(&mctx.iface, &ctrlz, 1);

  /* Wait for SEND OK/FAIL */
  k_sem_reset(&mdata.sem_response);
  ret = k_sem_take(&mdata.sem_response, timeout);
  if (ret < 0) {
    LOG_ERR("No send response");
    goto exit;
  }

  ret = modem_cmd_handler_get_error(&mdata.cmd_handler_data);
  if (ret != 0) {
    LOG_ERR("Send failed with error: %d", ret);
  }

exit:
  (void)modem_cmd_handler_update_cmds(&mdata.cmd_handler_data, NULL, 0U, false);
  k_sem_give(&mdata.cmd_handler_data.sem_tx_lock);

  if (ret < 0) {
    return ret;
  }

  return mdata.sock_written;
}

/*===========================================================================*/
/* Socket Offload Operations                                                 */
/*===========================================================================*/

static int offload_connect(void *obj, const struct sockaddr *addr,
                           socklen_t addrlen) {
  struct modem_socket *sock = (struct modem_socket *)obj;
  uint16_t dst_port = 0;
  char *protocol = "TCP";
  struct modem_cmd cmd[] = {
      MODEM_CMD("+QIOPEN: ", on_cmd_sockopen, 2U, ","),
  };
  char buf[128] = {0};
  int ret;
  char ip_str[NET_IPV6_ADDR_LEN];

  /* Verify modem is connected */
  if (!modem_is_connected()) {
    LOG_ERR("Modem not connected");
    errno = ENETUNREACH;
    return -1;
  }

  if (!modem_socket_is_allocated(&mdata.socket_config, sock)) {
    LOG_ERR("Invalid socket_id(%d)", sock->id);
    errno = EINVAL;
    return -1;
  }

  if (sock->is_connected) {
    LOG_ERR("Socket already connected");
    errno = EISCONN;
    return -1;
  }

  /* Get destination port */
  if (addr->sa_family == AF_INET6) {
    dst_port = ntohs(net_sin6(addr)->sin6_port);
  } else if (addr->sa_family == AF_INET) {
    dst_port = ntohs(net_sin(addr)->sin_port);
  }

  /* Only TCP supported */
  if (sock->ip_proto == IPPROTO_UDP) {
    LOG_ERR("UDP not supported");
    errno = ENOTSUP;
    return -1;
  }

  k_sem_reset(&mdata.sem_sock_conn);

  /* Format IP address */
  ret = modem_context_sprint_ip_addr(addr, ip_str, sizeof(ip_str));
  if (ret != 0) {
    LOG_ERR("IP format error: %d", ret);
    socket_close(sock);
    errno = -ret;
    return -1;
  }

  /* Build and send AT+QIOPEN command */
  snprintk(buf, sizeof(buf), "AT+QIOPEN=%d,%d,\"%s\",\"%s\",%d,0,0", 1,
           sock->id, protocol, ip_str, dst_port);

  LOG_DBG("Connecting: %s", buf);

  ret = modem_cmd_send_sync(buf, K_SECONDS(1));
  if (ret < 0) {
    LOG_ERR("QIOPEN command failed: %d", ret);
    socket_close(sock);
    errno = -ret;
    return -1;
  }

  /* Register handler for +QIOPEN response */
  ret = modem_cmd_handler_update_cmds(&mdata.cmd_handler_data, cmd,
                                      ARRAY_SIZE(cmd), true);
  if (ret < 0) {
    goto exit;
  }

  /* Wait for connection result */
  ret = k_sem_take(&mdata.sem_sock_conn, MDM_CMD_CONN_TIMEOUT);
  if (ret < 0) {
    LOG_ERR("Socket connect timeout");
    socket_close(sock);
    goto exit;
  }

  ret = modem_cmd_handler_get_error(&mdata.cmd_handler_data);
  if (ret != 0) {
    LOG_ERR("Socket connect failed: %d", ret);
    socket_close(sock);
    goto exit;
  }

  sock->is_connected = true;
  LOG_INF("Socket %d connected to %s:%d", sock->sock_fd, ip_str, dst_port);

  errno = 0;
  return 0;

exit:
  (void)modem_cmd_handler_update_cmds(&mdata.cmd_handler_data, NULL, 0U, false);
  errno = -ret;
  return -1;
}

static ssize_t offload_sendto(void *obj, const void *buf, size_t len, int flags,
                              const struct sockaddr *to, socklen_t tolen) {
  struct modem_socket *sock = (struct modem_socket *)obj;
  int ret;

  struct modem_cmd cmd[] = {
      MODEM_CMD_DIRECT(">", on_cmd_tx_ready),
      MODEM_CMD("SEND OK", on_cmd_send_ok, 0, ","),
      MODEM_CMD("SEND FAIL", on_cmd_send_fail, 0, ","),
  };

  if (!buf || len == 0) {
    errno = EINVAL;
    return -1;
  }

  if (sock->ip_proto == IPPROTO_UDP) {
    errno = ENOTSUP;
    return -1;
  }

  if (!sock->is_connected) {
    errno = ENOTCONN;
    return -1;
  }

  ret = send_socket_data(sock, to, cmd, ARRAY_SIZE(cmd), buf, len,
                         MDM_CMD_TIMEOUT);
  if (ret < 0) {
    errno = -ret;
    return -1;
  }

  errno = 0;
  return ret;
}


static ssize_t offload_recvfrom(void *obj, void *buf, size_t len,
                                int flags, struct sockaddr *from,
                                socklen_t *fromlen)
{
    struct modem_socket *sock = (struct modem_socket *)obj;
    char sendbuf[sizeof("AT+QIRD=##,####")] = {0};
    int ret;
    struct socket_read_data sock_data;
    size_t bytes_to_read;

    /* Command for length query: +QIRD: <total>,<have_read>,<unread> */
    struct modem_cmd length_cmd[] = {
        MODEM_CMD("+QIRD: ", on_cmd_sock_read_length, 3U, ","),
    };

    /* Command for data read: +QIRD: <len><CR><LF><data> */
    struct modem_cmd data_cmd[] = {
        MODEM_CMD("+QIRD: ", on_cmd_sock_readdata, 0U, ""),
    };

    if (!buf || len == 0) {
        errno = EINVAL;
        return -1;
    }

    if (flags & ZSOCK_MSG_PEEK) {
        errno = ENOTSUP;
        return -1;
    }

    /* Wait for data if blocking mode and no data pending */
    if (!(flags & ZSOCK_MSG_DONTWAIT)) {
        if (sock->packet_sizes[0] == 0) {
            modem_socket_wait_data(&mdata.socket_config, sock);
        }
    }

    /* Initialize sock_data */
    memset(&sock_data, 0, sizeof(sock_data));
    sock_data.recv_buf = buf;
    sock_data.recv_buf_len = len;
    sock_data.recv_addr = from;
    sock->data = &sock_data;
    mdata.sock_fd = sock->sock_fd;

    /*
     * Query available data length
     * Send: AT+QIRD=<id>,0
     * Response: +QIRD: <total>,<have_read>,<unread>
     */
    snprintk(sendbuf, sizeof(sendbuf), "AT+QIRD=%d,0", sock->id);

    ret = modem_cmd_send_with_handler(length_cmd, ARRAY_SIZE(length_cmd),
                                      sendbuf, MDM_CMD_TIMEOUT);
    if(ret < 0) {

        LOG_ERR("Length query failed: %d", ret);
        errno = -ret;
        ret = -1;
        goto exit;
    }

    /* Check if any data available */
    if(sock_data.unread_length == 0) {

        LOG_DBG("No data available");
        
        /* Clear tracking - modem confirmed empty */
        modem_socket_packet_size_update(&mdata.socket_config, sock, 0);
        if (flags & ZSOCK_MSG_DONTWAIT) {
            errno = EAGAIN;
            ret = -1;
            goto exit;
        }
        
        /* Blocking mode - wait for more data and retry */
        modem_socket_wait_data(&mdata.socket_config, sock);
        /* Recursive call - could also use a loop */
        sock->data = NULL;
        return offload_recvfrom(obj, buf, len, flags, from, fromlen);
    }

    /*
     *Read actual data
     * Read min(unread_length, user_buffer_len) bytes
     */
    bytes_to_read = MIN(sock_data.unread_length, len);
    snprintk(sendbuf, sizeof(sendbuf), "AT+QIRD=%d,%zd", sock->id, bytes_to_read);

    ret = modem_cmd_send_with_handler(data_cmd, ARRAY_SIZE(data_cmd),
                                      sendbuf, MDM_CMD_TIMEOUT);
    if(ret < 0) {

        LOG_ERR("Data read failed: %d", ret);
        errno = -ret;
        ret = -1;
        goto exit;
    }

    /*
     * Update tracking based on remaining data
     */
    size_t remaining = sock_data.unread_length - sock_data.recv_read_len;
    if(remaining > 0) {

        /* More data remains - keep signal raised */
        LOG_INF("More data remains: %zu bytes",  remaining);
        modem_socket_packet_size_update(&mdata.socket_config, sock, 1);
    } else {
        /* All data read - clear signal */
        LOG_INF("All data consumed");
        modem_socket_packet_size_update(&mdata.socket_config, sock, 0);
    }

    /* Copy source address if requested (for UDP) */
    if(from && fromlen) {
        *fromlen = sizeof(sock->dst);
        memcpy(from, &sock->dst, *fromlen);
    }
    errno = 0;
    ret = sock_data.recv_read_len;

exit:
    sock->data = NULL;
    return ret;
}
// static ssize_t offload_recvfrom(void *obj, void *buf, size_t len, int flags,
//                                 struct sockaddr *from, socklen_t *fromlen) {
//   struct modem_socket *sock = (struct modem_socket *)obj;
//   char sendbuf[sizeof("AT+QIRD=##,####")] = {0};
//   int ret;
//   struct socket_read_data sock_data;
//
//   struct modem_cmd data_cmd[] = {
//       MODEM_CMD("+QIRD: ", on_cmd_sock_readdata, 0U, ""),
//   };
//
//   if (!buf || len == 0) {
//     errno = EINVAL;
//     return -1;
//   }
//
//   if (flags & ZSOCK_MSG_PEEK) {
//     errno = ENOTSUP;
//     return -1;
//   }
//
//   /* Wait for data if blocking */
//   if (!(flags & ZSOCK_MSG_DONTWAIT)) {
//     if (sock->packet_sizes[0] == 0) {
//       modem_socket_wait_data(&mdata.socket_config, sock);
//     }
//   }
//
//   /* Build read command */
//   snprintk(sendbuf, sizeof(sendbuf), "AT+QIRD=%d,%zd", sock->id, len);
//
//   /* Setup receive buffer */
//   memset(&sock_data, 0, sizeof(sock_data));
//   sock_data.recv_buf = buf;
//   sock_data.recv_buf_len = len;
//   sock_data.recv_addr = from;
//   sock->data = &sock_data;
//   mdata.sock_fd = sock->sock_fd;
//
//   /* Send read command */
//   ret = modem_cmd_send_with_handler(
//         data_cmd, ARRAY_SIZE(data_cmd), 
//         sendbuf, MDM_CMD_TIMEOUT);
//
//   if(ret < 0) {
//     errno = -ret;
//     ret = -1;
//     goto exit;
//   }
//
//   /* Copy source address if requested */
//   if (from && fromlen) {
//     *fromlen = sizeof(sock->dst);
//     memcpy(from, &sock->dst, *fromlen);
//   }
//   errno = 0;
//   ret = sock_data.recv_read_len;
// exit:
//   sock->data = NULL;
//   return ret;
// }

static ssize_t offload_read(void *obj, void *buffer, size_t count) {
  return offload_recvfrom(obj, buffer, count, 0, NULL, 0);
}

static ssize_t offload_write(void *obj, const void *buffer, size_t count) {
  return offload_sendto(obj, buffer, count, 0, NULL, 0);
}

static int offload_close(void *obj) {

  struct modem_socket *sock = (struct modem_socket *)obj;

  if (!modem_socket_is_allocated(&mdata.socket_config, sock)) {
    return 0;
  }

  LOG_DBG("Closing socket %d", sock->sock_fd);

  if(sock->is_connected) {
    socket_close(sock);
  }

  return 0;
}

static int offload_ioctl(void *obj, unsigned int request, va_list args) {
  switch (request) {
  case ZFD_IOCTL_POLL_PREPARE: {
    struct zsock_pollfd *pfd;
    struct k_poll_event **pev;
    struct k_poll_event *pev_end;

    pfd = va_arg(args, struct zsock_pollfd *);
    pev = va_arg(args, struct k_poll_event **);
    pev_end = va_arg(args, struct k_poll_event *);

    return modem_socket_poll_prepare(&mdata.socket_config, obj, pfd, pev,
                                     pev_end);
  }
  case ZFD_IOCTL_POLL_UPDATE: {
    struct zsock_pollfd *pfd;
    struct k_poll_event **pev;

    pfd = va_arg(args, struct zsock_pollfd *);
    pev = va_arg(args, struct k_poll_event **);

    return modem_socket_poll_update(obj, pfd, pev);
  }
  default:
    errno = EINVAL;
    return -1;
  }
}

static ssize_t offload_sendmsg(void *obj, const struct msghdr *msg, int flags) {

  ssize_t sent = 0;
  int rc;
  for (int i = 0; i < msg->msg_iovlen; i++) {

    const char *buf = msg->msg_iov[i].iov_base;
    size_t len = msg->msg_iov[i].iov_len;
    while (len > 0) {

      rc = offload_sendto(obj, buf, len, flags, msg->msg_name, msg->msg_namelen);
      if(rc < 0) {

        if(rc == -EAGAIN) {

            k_sleep(K_MSEC(100));
        } else {
            return rc;
        }
      } else {
        sent += rc;
        buf += rc;
        len -= rc;
      }
    }
  }

  return sent;
}

/*===========================================================================*/
/* Socket Options                                                            */
/*===========================================================================*/

/*
 * With CONFIG_NET_SOCKETS_OFFLOAD_DISPATCHER, every socket() call first
 * returns a placeholder fd. Interface selection happens when the caller
 * does setsockopt(SO_BINDTODEVICE): the dispatcher resolves the ifreq name,
 * sees this interface has net_if_socket_offload_set() pointing at
 * offload_socket() (set in modem_net_iface_init() below), creates the real
 * modem-backed fd against our vtable - and then replays the very same
 * SO_BINDTODEVICE setsockopt() against *that* fd. By the time it reaches us
 * the interface has already been chosen, so this just needs to succeed
 * instead of the NULL-vtable EOPNOTSUPP that used to make
 * mqtt_client_tcp_connect() abort the connection outright.
 */
static int offload_setsockopt(void *obj, int level, int optname,
                              const void *optval, socklen_t optlen)
{
    ARG_UNUSED(obj);
    ARG_UNUSED(optval);
    ARG_UNUSED(optlen);

    if (level == SOL_SOCKET && optname == SO_BINDTODEVICE) {
        return 0;
    }

    errno = ENOPROTOOPT;
    return -1;
}

/*===========================================================================*/
/* Socket Operations VTable                                                  */
/*===========================================================================*/

static const struct socket_op_vtable offload_socket_fd_op_vtable = {
    .fd_vtable =
        {
            .read = offload_read,
            .write = offload_write,
            .close = offload_close,
            .ioctl = offload_ioctl,
        },
    .bind = NULL,
    .connect = offload_connect,
    .sendto = offload_sendto,
    .recvfrom = offload_recvfrom,
    .listen = NULL,
    .accept = NULL,
    .sendmsg = offload_sendmsg,
    .getsockopt = NULL,
    .setsockopt = offload_setsockopt,
};

/*===========================================================================*/
/* Socket Creation                                                           */
/*===========================================================================*/

static bool offload_is_supported(int family, int type, int proto) {

  if (family != AF_INET && family != AF_INET6) {
    return false;
  }
  if (type != SOCK_STREAM) {
    return false;
  }
  if (proto != IPPROTO_TCP) {
    return false;
  }
  return true;
}

static int offload_socket(int family, int type, int proto) {
  int ret;

  /* Check if modem is ready */
  if (!modem_is_connected()) {
    LOG_WRN("Modem not connected, socket creation may fail");
  }

  ret = modem_socket_get(&mdata.socket_config, family, type, proto);
  if (ret < 0) {
    errno = -ret;
    return -1;
  }

  LOG_DBG("Socket created: fd=%d", ret);
  errno = 0;
  return ret;
}

/*===========================================================================*/
/* Network Interface                                                         */
/*===========================================================================*/

static void modem_net_iface_init(struct net_if *iface) {
  const struct device *dev = net_if_get_device(iface);
  struct modem_data *data = dev->data;

  net_if_set_link_addr(iface, modem_get_mac(dev), sizeof(data->mac_addr),
                       NET_LINK_ETHERNET);
  data->net_iface = iface;

  net_if_socket_offload_set(iface, offload_socket);

  LOG_INF("Modem network interface initialized");
}

static struct offloaded_if_api api_funcs = {
    .iface_api.init = modem_net_iface_init,
};

/*===========================================================================*/
/* Public API                                                                */
/*===========================================================================*/

int modem_socket_offload_init(void) {
  int ret;

  LOG_DBG("Initializing socket offload");

  /* Initialize socket configuration */
  ret = modem_socket_init(&mdata.socket_config, &mdata.sockets[0],
                          ARRAY_SIZE(mdata.sockets), MDM_BASE_SOCKET_NUM,
                          true, /* packets_reinit_after_new */
                          &offload_socket_fd_op_vtable);
  if (ret < 0) {
    LOG_ERR("Socket config init failed: %d", ret);
    return ret;
  }

  LOG_INF("Socket offload initialized");
  return 0;
}

struct net_if *modem_socket_get_iface(void) { return mdata.net_iface; }

bool modem_socket_is_ready(void) {
  return modem_is_connected() && mdata.pdp_active;
}

/*===========================================================================*/
/* Device Registration                                                       */
/*===========================================================================*/

/*
 * api_funcs/offload_is_supported/offload_socket are only visible in this
 * file (the vtable and family/type/proto checks are socket-module details),
 * so the Zephyr device/socket-offload registration macros live here too,
 * rather than in core.c reaching back in through a getter.
 */

NET_DEVICE_DT_INST_OFFLOAD_DEFINE(0, modem_init, NULL,
                                   &mdata, NULL,
                                   CONFIG_MODEM_QUECTEL_BG9X_INIT_PRIORITY,
                                   &api_funcs, MDM_MAX_DATA_LENGTH);

NET_SOCKET_OFFLOAD_REGISTER(quectel_bg9x, CONFIG_NET_SOCKETS_OFFLOAD_PRIORITY,
                             AF_UNSPEC, offload_is_supported, offload_socket);
