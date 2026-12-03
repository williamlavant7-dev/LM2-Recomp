// Local Play between PCs: what ldn.c (the local network) and bsd.c (the game's sockets) share.
//
// On a Switch, nn::ldn makes a wireless network of consoles with addresses 10.114.0.x and the game (nn::pia) talks
// over UDP sockets to those addresses. Here each copy of the game has one UDP port on the real network (ldn.c): it
// finds and joins other copies' networks there, and carries the game's datagrams, wrapped with their 10.114.0.x
// addresses and ports, to the right copy, whose sockets (bsd.c) get them as if they came over the air.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define LDN_BROADCAST_IP 0x0A72FFFFu  // 10.114.255.255

// ldn.c: this console's address on the network it hosts or joined (host order), 0 when on none
uint32_t ldn_my_ip(void);
// ldn.c: send a datagram from this console's socket (src_port) to dst_ip:dst_port on the network (host order);
// returns 0 when there is no network to send it on
int ldn_send_data(uint16_t src_port, uint32_t dst_ip, uint16_t dst_port, const void *data, size_t n);

// bsd.c: a datagram for this console from src_ip:src_port, to the socket bound to dst_port
void bsd_deliver(uint32_t src_ip, uint16_t src_port, uint16_t dst_port, const void *data, size_t n);
