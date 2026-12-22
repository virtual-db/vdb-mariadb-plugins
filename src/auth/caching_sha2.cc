/* caching_sha2.cc: vdb_mariadb_auth asks the client for caching_sha2_password,
   MySQL 8's default, which MariaDB 11.8 has as a plug-in (product doc 03 §3.1). */
#include "auth/relay.h"

static int vdb_auth_sha2(MYSQL_PLUGIN_VIO *vio, MYSQL_SERVER_AUTH_INFO *info) {
  return vdb_relay_authenticate(vio, info, "caching_sha2_password");
}

struct st_mysql_auth vdb_mariadb_auth_handler = {MYSQL_AUTHENTICATION_INTERFACE_VERSION,
                                               "caching_sha2_password",
                                               vdb_auth_sha2,
    /* No password is stored in VDB. */
    nullptr, nullptr};
