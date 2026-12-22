#ifndef _SWITCH2_AES128_H_
#define _SWITCH2_AES128_H_

#include <cstdint>

/* AES-128 encryption of one 16-byte block (ECB). The Switch 2 pairing challenge (bulk command 0x15/0x02)
 * is the only user. ponytail: encrypt-only, plain S-box table, not constant-time; fine for one pairing
 * reply. Self-check: build Aes128.cpp on the host with -DAES128_SELFTEST. */
namespace aes128
{
	void encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
}

#endif // _SWITCH2_AES128_H_
