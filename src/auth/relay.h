/* relay.h: the login relay shared by vdb_mariadb_auth and
   vdb_mariadb_auth_native (implementation plan doc 08 §4). */
#ifndef VDB_AUTH_RELAY_H
#define VDB_AUTH_RELAY_H

#include <my_global.h>
#include "mysql/plugin_auth.h"

/* Run one login: method is the client plug-in this server plug-in asks for. */
int vdb_relay_authenticate(MYSQL_PLUGIN_VIO *vio, MYSQL_SERVER_AUTH_INFO *info, const char *method);

#endif
