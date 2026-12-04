//
// Silt authd password verification bridge for OpenSSH sshd.
//

#include "includes.h"

#include <stddef.h>

#include "packet.h"
#include "sshkey.h"
#include "hostfile.h"
#include "auth.h"

#include <silt_auth.h>

int
sys_auth_passwd(struct ssh *ssh, const char *password)
{
    Authctxt *authctxt = ssh != NULL ? ssh->authctxt : NULL;

    if (authctxt == NULL || !authctxt->valid || authctxt->pw == NULL ||
        authctxt->pw->pw_name == NULL || password == NULL) {
        return 0;
    }

    return silt_auth_verify_password(authctxt->pw->pw_name, password, NULL) == 0 ? 1 : 0;
}
