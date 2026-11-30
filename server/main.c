#include "embed.h"
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int apply_session_password(int argc, char **argv)
{
    const char *key = getenv("BANANAFIGHTER_KEY");
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "-k"))
            key = argv[i + 1];
    if (key && key[0]) {
        server_set_session_password(key);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "-v") == 0 || strcmp(argv[a], "--version") == 0) {
            printf("BananaFighter server %s\n", BF_VERSION);
            return 0;
        }
    }
    if (crypto_session_init() != 0)
        return 1;
    if (!apply_session_password(argc, argv)) {
        fprintf(stderr,
                "warning: no session password (-k / BANANAFIGHTER_KEY). "
                "Lobby handshake is cleartext ECDH and can be MITM'd on "
                "untrusted networks. Set a shared key on server and clients.\n");
    }
    if (server_run_forever() < 0)
        return 1;
    return 0;
}
