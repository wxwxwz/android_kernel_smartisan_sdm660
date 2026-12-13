#ifndef _NET_MAP_H_
#define _NET_MAP_H_

#include <linux/types.h>
#include <linux/ioctl.h>
#define OSBORN44_ETH_P_MAP 0xda1a
#define OSBORN44_ARPHRD_RAWIP 530

struct rmnet_map_header_s {
#ifndef RMNET_USE_BIG_ENDIAN_STRUCTS
	__u8  pad_len:6;
	__u8  reserved_bit:1;
	__u8  cd_bit:1;
#else
	__u8  cd_bit:1;
	__u8  reserved_bit:1;
	__u8  pad_len:6;
#endif /* RMNET_USE_BIG_ENDIAN_STRUCTS */
	__u8  mux_id;
	__u16 pkt_len;
}  __attribute__((aligned(1)));

#define RMNET_MAP_GET_MUX_ID(Y) (((struct rmnet_map_header_s *)Y->data)->mux_id)
#define RMNET_MAP_GET_CD_BIT(Y) (((struct rmnet_map_header_s *)Y->data)->cd_bit)
#define RMNET_MAP_GET_PAD(Y) (((struct rmnet_map_header_s *)Y->data)->pad_len)
#define RMNET_MAP_GET_CMD_START(Y) ((struct rmnet_map_control_command_s *) \
				  (Y->data + sizeof(struct rmnet_map_header_s)))
#define RMNET_MAP_GET_LENGTH(Y) (ntohs( \
			       ((struct rmnet_map_header_s *)Y->data)->pkt_len))

#define RMNET_IP_VER_MASK 0xF0
#define RMNET_IPV4        0x40
#define RMNET_IPV6        0x60

#endif /* _NET_MAP_H_ */
