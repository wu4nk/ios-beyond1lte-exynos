/*
 * What hakios-awdld needs of the kernel's headers that the iOS SDK does not carry: BPF, routing messages, the IPv6
 * interface requests, feth's driver requests (from xnu-8796.121.2 bsd/net/{bpf,route,if_fake_var}.h and
 * bsd/netinet6/in6_var.h), and /dev/hakios-awdl's (drivers/wifi/hakios.lx.c).
 */
#ifndef AWDL_COMPAT_H
#define AWDL_COMPAT_H

#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <net/if.h>
#include <netinet/in.h>

/* /dev/hakios-awdl */
struct hakios_awdl_start {
	uint32_t channel;
	uint8_t address[6];
	uint8_t pad[2];
};
struct hakios_awdl_counts {
	uint64_t heard, dropped, sent, unsent;
};
#define HAKIOS_AWDL_START       _IOW('W', 1, struct hakios_awdl_start)
#define HAKIOS_AWDL_STOP        _IO('W', 2)
#define HAKIOS_AWDL_COUNTS      _IOR('W', 3, struct hakios_awdl_counts)

/* BPF */
struct bpf_timeval32 {
	int32_t tv_sec;
	int32_t tv_usec;
};
struct bpf_hdr_compat {
	struct bpf_timeval32 bh_tstamp;
	uint32_t bh_caplen;
	uint32_t bh_datalen;
	unsigned short bh_hdrlen;
};
#define BPF_WORDALIGN_COMPAT(x) (((x) + (sizeof(int32_t) - 1)) & ~(sizeof(int32_t) - 1))
#ifndef BIOCGBLEN
#define BIOCGBLEN       _IOR('B', 102, u_int)
#define BIOCSBLEN       _IOWR('B', 102, u_int)
#define BIOCSETIF       _IOW('B', 108, struct ifreq)
#define BIOCIMMEDIATE   _IOW('B', 112, u_int)
#define BIOCSHDRCMPLT   _IOW('B', 117, u_int)
#define BIOCSSEESENT    _IOW('B', 119, u_int)
#endif

/* routing messages */
struct rt_metrics_compat {
	uint32_t rmx_locks, rmx_mtu, rmx_hopcount;
	int32_t rmx_expire;
	uint32_t rmx_recvpipe, rmx_sendpipe, rmx_ssthresh, rmx_rtt, rmx_rttvar, rmx_pksent, rmx_state, rmx_filler[3];
};
struct rt_msghdr_compat {
	unsigned short rtm_msglen;
	unsigned char rtm_version;
	unsigned char rtm_type;
	unsigned short rtm_index;
	int rtm_flags;
	int rtm_addrs;
	pid_t rtm_pid;
	int rtm_seq;
	int rtm_errno;
	int rtm_use;
	uint32_t rtm_inits;
	struct rt_metrics_compat rtm_rmx;
};
#define RTM_VERSION_COMPAT      5
#define RTM_ADD_COMPAT          0x1
#define RTM_DELETE_COMPAT       0x2
#define RTF_UP_COMPAT           0x1
#define RTF_HOST_COMPAT         0x4
#define RTF_LLINFO_COMPAT       0x400
#define RTF_STATIC_COMPAT       0x800
#define RTA_DST_COMPAT          0x1
#define RTA_GATEWAY_COMPAT      0x2

/* IPv6 on an interface */
struct in6_addrlifetime_compat {
	time_t ia6t_expire;
	time_t ia6t_preferred;
	uint32_t ia6t_vltime;
	uint32_t ia6t_pltime;
};
struct in6_aliasreq_compat {
	char ifra_name[IFNAMSIZ];
	struct sockaddr_in6 ifra_addr;
	struct sockaddr_in6 ifra_dstaddr;
	struct sockaddr_in6 ifra_prefixmask;
	int ifra_flags;
	struct in6_addrlifetime_compat ifra_lifetime;
};
#define SIOCPROTOATTACH_IN6_COMPAT      _IOWR('i', 110, struct in6_aliasreq_compat)
#define SIOCLL_START_COMPAT             _IOWR('i', 130, struct in6_aliasreq_compat)

/* feth */
struct ifdrv_compat {
	char ifd_name[IFNAMSIZ];
	unsigned long ifd_cmd;
	size_t ifd_len;
	void *ifd_data;
};
#define SIOCSDRVSPEC_COMPAT     _IOW('i', 123, struct ifdrv_compat)
#ifndef SIOCIFCREATE
#define SIOCIFCREATE            _IOWR('i', 120, struct ifreq)
#endif
#ifndef SIOCSIFLLADDR
#define SIOCSIFLLADDR           _IOW('i', 60, struct ifreq)
#endif
#define IF_FAKE_S_CMD_SET_PEER  1
struct if_fake_request_compat {
	uint64_t iffr_reserved[4];
	union {
		char iffru_buf[128];
		char iffru_peer_name[IFNAMSIZ];
	} iffr_u;
};

#endif
