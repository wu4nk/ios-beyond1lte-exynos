/*
 * The AirDrop receiver of hakios-awdld (Everyone mode only): the _airdrop._tcp service told by mDNS, and an HTTPS
 * server answering /Discover, /Ask and /Upload as OpenDrop's receiver does (https://github.com/seemoo-lab/opendrop).
 * Uploads are accepted without asking, and unpacked (gzip, cpio) under a directory of their own.
 *
 * Portable C (mbedTLS, zlib, pthreads), so that it can be tried on a Linux host (test/airdrop-test.sh).
 */
#ifndef AIRDROP_H
#define AIRDROP_H

#include <netinet/in.h>
#include <stdint.h>

struct airdrop_config {
	const char *name;		/* the name the senders show (ReceiverComputerName) */
	const char *model;		/* ReceiverModelName */
	const char *dir;		/* where uploads go (a directory for each) */
	const char *cert, *key;		/* PEM files: the TLS server's certificate and key */
	unsigned port;			/* (8770) */
	unsigned ifindex;		/* the interface the server is bound to; 0: any */
	unsigned long long keep_free;	/* bytes the uploads leave free on dir's volume */
	int owner_uid, owner_gid;	/* the received files' owner; -1: left alone */
};

/* the HTTPS server on its own threads; 0 or an errno */
int airdrop_start(const struct airdrop_config *config);

struct mdns_config {
	unsigned ifindex;		/* the interface queries are answered on; 0: any (a test) */
	struct in6_addr address;	/* the AAAA record */
	char host[64];			/* "<host>.local" */
	char instance[32];		/* "<instance>._airdrop._tcp.local" */
	unsigned port;			/* the SRV record's */
	unsigned udp_port;		/* (5353; another for a test) */
};

/* the mDNS responder on a thread of its own; 0 or an errno */
int mdns_start(const struct mdns_config *config);
/* announce again soon (a new AWDL peer) */
void mdns_kick(void);

#endif
