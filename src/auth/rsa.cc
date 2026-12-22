/* rsa.cc: the RSA key pair of a caching_sha2_password login without TLS. As
   MySQL does, the private key is private_key.pem in the data directory (the
   server's working directory), made on first use when it is not there. */
#include "auth/rsa.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <memory>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

namespace {
constexpr char kKeyFile[] = "private_key.pem";

struct Free {
  void operator()(EVP_PKEY *p) const { EVP_PKEY_free(p); }
  void operator()(EVP_PKEY_CTX *p) const { EVP_PKEY_CTX_free(p); }
  void operator()(BIO *p) const { BIO_free(p); }
  void operator()(FILE *p) const { fclose(p); }
};

struct Keys {
  std::unique_ptr<EVP_PKEY, Free> pkey;
  std::string pem;

  Keys() {
    load();
    if (pkey == nullptr) make();
    if (pkey == nullptr) return;
    const std::unique_ptr<BIO, Free> b(BIO_new(BIO_s_mem()));
    if (b == nullptr || PEM_write_bio_PUBKEY(b.get(), pkey.get()) != 1) return;
    char *p = nullptr;
    const long n = BIO_get_mem_data(b.get(), &p);
    if (n > 0) pem.assign(p, static_cast<size_t>(n));
  }

 private:
  void load() {
    const std::unique_ptr<FILE, Free> f(fopen(kKeyFile, "re"));
    if (f == nullptr) return;
    pkey.reset(PEM_read_PrivateKey(f.get(), nullptr, nullptr, nullptr));
    if (pkey != nullptr && !EVP_PKEY_is_a(pkey.get(), "RSA")) pkey.reset();
  }

  /* A key that cannot be written still serves until the server stops. */
  void make() {
    pkey.reset(EVP_RSA_gen(2048));
    if (pkey == nullptr) return;
    const int fd = open(kKeyFile, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) return;
    const std::unique_ptr<FILE, Free> f(fdopen(fd, "w"));
    if (f == nullptr) {
      close(fd);
      return;
    }
    PEM_write_PrivateKey(f.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr);
  }
};

const Keys &keys() {
  static const Keys k;
  return k;
}
}  // namespace

const std::string &vdb_rsa_public_pem() { return keys().pem; }

bool vdb_rsa_decrypt(const unsigned char *in, size_t len, std::string *plain) {
  EVP_PKEY *k = keys().pkey.get();
  if (k == nullptr || len != static_cast<size_t>(EVP_PKEY_get_size(k))) return false;
  const std::unique_ptr<EVP_PKEY_CTX, Free> c(EVP_PKEY_CTX_new(k, nullptr));
  size_t n = len;
  plain->resize(len);
  if (c == nullptr || EVP_PKEY_decrypt_init(c.get()) <= 0 ||
      EVP_PKEY_CTX_set_rsa_padding(c.get(), RSA_PKCS1_OAEP_PADDING) <= 0 ||
      EVP_PKEY_decrypt(c.get(), reinterpret_cast<unsigned char *>(plain->data()), &n, in, len) <= 0)
    return false;
  plain->resize(n);
  return true;
}
