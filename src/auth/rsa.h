/* rsa.h: the key pair a caching_sha2_password client without TLS encrypts its
   password with. MariaDB has no such keys of its own. */
#ifndef VDB_AUTH_RSA_H
#define VDB_AUTH_RSA_H

#include <string>

/* The public key as PEM, or "" when there is no key. */
const std::string &vdb_rsa_public_pem();

/* Decrypt a password packet. Returns false when it was not encrypted with the
   public key. The caller wipes *plain. */
bool vdb_rsa_decrypt(const unsigned char *in, size_t len, std::string *plain);

#endif
