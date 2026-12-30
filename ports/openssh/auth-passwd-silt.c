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

extern int silt_credential_close(uint32_t token);

int
sys_auth_passwd(struct ssh *ssh, const char *password)
{
    Authctxt *authctxt = ssh != NULL ? ssh->authctxt : NULL;

    if (authctxt == NULL || !authctxt->valid || authctxt->pw == NULL ||
        authctxt->pw->pw_name == NULL || authctxt->pw->pw_name[0] == '\0' ||
        password == NULL) {
        return 0;
    }

    uint32_t token = 0;
    if (silt_auth_verify_password(authctxt->pw->pw_name, password, &token) != 0) {
        return 0;
    }
    if (token == 0) {
        return 0;
    }
    // sys_auth_passwd() executes in the privileged sshd monitor prior to
    // session fork; applying a monitor-PID-bound token here would drop monitor
    // privileges prematurely. Verify that authd minted a live credential token
    // and release its handle cleanly without leaking or ignoring close errors.
    if (silt_credential_close(token) != 0) {
        return 0;
    }
    return 1;
}
