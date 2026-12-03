#ifndef HIO_INCLUDE_CLOUD_CONFIG_H_
#define HIO_INCLUDE_CLOUD_CONFIG_H_

#include "hio_cloud_transfer.h"

/* HIO includes */
#include <hio/hio_cloud.h>

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum hio_cloud_protocol {
	HIO_CLOUD_PROTOCOL_FLAP_HASH = 0,
	HIO_CLOUD_PROTOCOL_FLAP_DTLS,
};

#if defined(CONFIG_HIO_CLOUD_SPOOL)
enum hio_cloud_spool_mode {
	/* Store every data message before sending it, delete it once sent */
	HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD = 0,
	/* Store a data message only when its send failed */
	HIO_CLOUD_SPOOL_MODE_ON_FAILURE = 1,
};
#endif

struct hio_cloud_config {
	enum hio_cloud_protocol protocol;
	char addr[40];
	char addr2[40];
	char addr3[40];
	int port_signed;
	int port_dtls;
	int failover;
#if defined(CONFIG_HIO_CLOUD_SPOOL)
	enum hio_cloud_spool_mode spool_mode;
	/* Transfer timeout of hio_cloud_send() with an active spool [s] */
	int spool_send_timeout;
#endif
};

extern struct hio_cloud_config g_hio_cloud_config;

int hio_cloud_config_init(void);

#ifdef __cplusplus
}
#endif

#endif /* HIO_INCLUDE_CLOUD_CONFIG_H_ */
