#ifndef DOCSPP_ISOLATED_EXEC_H
#define DOCSPP_ISOLATED_EXEC_H
#include "common.h"

/* Takes committed text and sends either ERR or an entire execution stream. */
void isolated_exec(sock_t client, const char *script, const char *peer, const char *user);
#endif
