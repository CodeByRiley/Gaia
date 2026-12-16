#ifndef NET_DNS_H
#define NET_DNS_H

#include <utilities/types.h>

struct dns_header {
  u16 id;
  u16 flags;
  u16 question_count;
  u16 answer_count;
  u16 authority_count;
  u16 additional_count;
} PACKED;

_Static_assert(sizeof(struct dns_header) == 12,
               "Invalid DNS header size");

void dns_init(void);

int dns_query(const char* host, u16 id);

void dns_input(const u8 *payload, u16 len);

void dns_tick(void);

#endif
