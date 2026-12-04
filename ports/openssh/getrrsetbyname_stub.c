#include "includes.h"

int getrrsetbyname(const char* hostname, unsigned int rdclass,
                   unsigned int rdtype, unsigned int flags,
                   struct rrsetinfo** res) {
    (void)hostname;
    (void)rdclass;
    (void)rdtype;
    (void)flags;
    if (res) {
        *res = NULL;
    }
    return ERRSET_FAIL;
}

void freerrset(struct rrsetinfo* rrset) {
    (void)rrset;
}
