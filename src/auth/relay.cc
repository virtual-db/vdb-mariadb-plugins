/* relay.cc: the exchange of product doc 03 §3.2. The Source decides every
   login: vdb-mariadb opens a verified TLS connection to it and returns the
   Source's own challenge for the account; the plug-in sends it to the client
   as an authentication-method switch, forwards the client's answer, and on
   the Source's fast path the password never reaches VDB. When the Source
   wants the password, the plug-in asks the client exactly as a stock server
   does on a cache miss (in clear over TLS or a Unix socket, otherwise with
   mariadbd's own RSA keys), sends it once and wipes it. The session then runs
   as the account vdb-mariadb returns. Starts from the authentication spike,
   which passed 73 of 73 checks. */
#include <cstring>
#include <string>

#include "auth/relay.h"
#include "auth/rsa.h"
#include "common/conn.h"

#include <my_global.h>
#include "my_sys.h"
#include "mysql_com.h"
#include "mysqld_error.h"
#include "sql_class.h"

namespace {
constexpr unsigned char kFastAuthSuccess = '\3';
constexpr unsigned char kPerformFullAuth = '\4';
constexpr unsigned char kRequestPublicKey = '\2';

void wipe(std::string *s) {
  if (!s->empty()) explicit_bzero(s->data(), s->size());
  s->clear();
}

/* A refusal from the Source keeps its own code; for "access denied" mariadbd
   produces its standard message with the client's own host. */
int deny(uint32_t code, const std::string &msg) {
  if (code != 0 && code != ER_ACCESS_DENIED_ERROR) my_printf_error(code, "%s", MYF(0), msg.c_str());
  return CR_ERROR;
}

/* The login connection; its destructor aborts an unfinished login so the
   Source connection is never leaked. */
struct Login {
  Vdb_conn conn;
  bool open = false;
  Login() = default;
  Login(const Login &) = delete;
  Login &operator=(const Login &) = delete;
  Login(Login &&) = delete;
  Login &operator=(Login &&) = delete;
  ~Login() {
    if (open) {
      const vdb::daemon::Empty m;
      conn.call(vdb_proto::OP_AUTH_ABORT, m, nullptr, nullptr);
    }
  }
};

int accept(const vdb::daemon::AuthReply &r, MYSQL_SERVER_AUTH_INFO *info, bool tls) {
  if (r.account().empty() || r.user().size() > USERNAME_LENGTH) return CR_ERROR;
  /* REQUIRE SSL on the Source: the client must use TLS to reach VDB too; a
     Unix socket does not count, as in stock MySQL. */
  if (r.require_ssl() && !tls) return CR_ERROR;
  strmake(info->authenticated_as, r.user().c_str(), sizeof(info->authenticated_as) - 1);
  strmake(info->external_user, r.account().c_str(), sizeof(info->external_user) - 1);
  return CR_OK;
}
}  // namespace

int vdb_relay_authenticate(MYSQL_PLUGIN_VIO *vio, MYSQL_SERVER_AUTH_INFO *info, const char *method) {
  MYSQL_PLUGIN_VIO_INFO vi{};
  vio->info(vio, &vi);
  const bool tls = vi.tls != 0;
  const bool secure = tls || vi.protocol != MYSQL_PLUGIN_VIO_INFO::MYSQL_VIO_TCP;
  Login login;
  std::string err;
  if (!login.conn.connect(vdb::daemon::CONN_LOGIN, 0, &err)) return CR_ERROR;
  vdb::daemon::AuthBegin b;
  /* mariadbd sets info->user_name only when a plug-in reads a packet. A login
     that reached this plug-in by a method switch has not read one yet. */
  const char *user = info->thd->security_ctx->user;
  if (user == nullptr) return CR_ERROR;
  b.set_user(user);
  b.set_host(info->host_or_ip, info->host_or_ip_length);
  b.set_method(method);
  b.set_secure(secure);
  b.set_tls(tls);
  vdb::daemon::AuthBeginReply br;
  vdb::Error e;
  if (login.conn.call(vdb_proto::OP_AUTH_BEGIN, b, &br, &e) != 0) return CR_ERROR;
  if (br.refused()) return deny(br.code(), br.message());
  if (br.scramble().size() < SCRAMBLE_LENGTH) return CR_ERROR;
  login.open = true;

  /* The Source's challenge, sent to the client as this method's challenge. */
  char nonce[SCRAMBLE_LENGTH + 1];
  memcpy(nonce, br.scramble().data(), SCRAMBLE_LENGTH);
  nonce[SCRAMBLE_LENGTH] = 0;
  if (vio->write_packet(vio, reinterpret_cast<const unsigned char *>(nonce), SCRAMBLE_LENGTH + 1))
    return CR_AUTH_HANDSHAKE;
  memcpy(info->thd->scramble, nonce, SCRAMBLE_LENGTH + 1);

  unsigned char *pkt = nullptr;
  int len = vio->read_packet(vio, &pkt);
  if (len < 0) return CR_AUTH_HANDSHAKE;
  const bool empty = len == 0 || (len == 1 && pkt[0] == 0);
  info->password_used = empty ? PASSWORD_USED_NO : PASSWORD_USED_YES;

  vdb::daemon::AuthAnswer a;
  a.set_answer(reinterpret_cast<const char *>(pkt), len);
  vdb::daemon::AuthReply ar;
  if (login.conn.call(vdb_proto::OP_AUTH_ANSWER, a, &ar, &e) != 0) return CR_ERROR;
  if (ar.result() == vdb::daemon::AUTH_ACCEPTED) {
    login.open = false;
    if (!empty && strcmp(method, "caching_sha2_password") == 0 && vio->write_packet(vio, &kFastAuthSuccess, 1))
      return CR_AUTH_HANDSHAKE;
    return accept(ar, info, tls);
  }
  if (ar.result() != vdb::daemon::AUTH_PASSWORD_NEEDED) {
    login.open = false;
    return deny(ar.code(), ar.message());
  }

  /* The Source wants the password: the same exchange as stock mariadbd on a cache miss. */
  if (vio->write_packet(vio, &kPerformFullAuth, 1)) return CR_AUTH_HANDSHAKE;
  len = vio->read_packet(vio, &pkt);
  if (len <= 0) return CR_AUTH_HANDSHAKE;
  std::string password;
  if (secure) {
    password.assign(reinterpret_cast<const char *>(pkt), strnlen(reinterpret_cast<const char *>(pkt), len));
    explicit_bzero(pkt, len);
  } else {
    if (len == 1 && pkt[0] == kRequestPublicKey) {
      const std::string &pem = vdb_rsa_public_pem();
      if (pem.empty() ||
          vio->write_packet(vio, reinterpret_cast<const unsigned char *>(pem.data()), static_cast<int>(pem.size())))
        return CR_ERROR;
      len = vio->read_packet(vio, &pkt);
      if (len <= 0) return CR_ERROR;
    }
    if (!vdb_rsa_decrypt(pkt, static_cast<size_t>(len), &password)) {
      wipe(&password);
      return CR_ERROR;
    }
    for (size_t i = 0; i < password.size(); i++) password[i] ^= nonce[i % SCRAMBLE_LENGTH];
    /* The client's terminating zero, without leaving a copy behind. */
    const size_t n = strnlen(password.data(), password.size());
    explicit_bzero(password.data() + n, password.size() - n);
    password.resize(n);
  }
  vdb::daemon::AuthPass p;
  p.set_password(password);
  wipe(&password);
  vdb::daemon::AuthReply pr;
  const int rc = login.conn.call(vdb_proto::OP_AUTH_PASS, p, &pr, &e);
  std::string *pw = p.mutable_password();
  wipe(pw);
  login.open = false;  // vdb-mariadb closes the Source connection after a password step
  if (rc != 0) return CR_ERROR;
  if (pr.result() != vdb::daemon::AUTH_ACCEPTED) return deny(pr.code(), pr.message());
  return accept(pr, info, tls);
}
