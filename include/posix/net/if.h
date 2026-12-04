#pragma once

#define IF_NAMESIZE 16
#define IFNAMSIZ    16

unsigned int if_nametoindex(const char* ifname);
