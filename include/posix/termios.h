#pragma once

#define ECHO 1U
#define ISIG 4U
#define TOSTOP 8U
#define NOFLSH 16U
#define ECHOE 32U
#define ECHOK 64U
#define ECHONL 128U
#define ICRNL 1U
#define INLCR 2U
#define IGNCR 4U
#define ISTRIP 8U
#define IGNPAR 16U
#define PARMRK 32U
#define INPCK 64U
#define IXON 128U
#define IXANY 256U
#define IXOFF 512U
#define OPOST 1U
#define ONLCR 2U
#define CSIZE 0x30U
#define CS7 0x20U
#define CS8 0x30U
#define PARENB 0x40U
#define PARODD 0x80U
#define VERASE 0
#define VKILL 1
#define VEOF 2
#define VINTR 3
#define VSUSP 4
#define VMIN 5
#define VTIME 6
#define VQUIT 7
#define VSTART 8
#define VSTOP 9

#include <stdint.h>

typedef uint32_t tcflag_t;
typedef uint8_t cc_t;
typedef uint32_t speed_t;

#define NCCS 20

struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t c_cc[NCCS];
    speed_t c_ispeed;
    speed_t c_ospeed;
};

#define TCSANOW 0
#define TCSADRAIN 1
#define TCSAFLUSH 2
#define ICANON (1U << 1)
#define TCIFLUSH 0
#define TCOFLUSH 1
#define TCIOFLUSH 2

#define B0      0U
#define B50     50U
#define B75     75U
#define B110    110U
#define B134    134U
#define B150    150U
#define B200    200U
#define B300    300U
#define B600    600U
#define B1200   1200U
#define B1800   1800U
#define B2400   2400U
#define B4800   4800U
#define B9600   9600U
#define B19200  19200U
#define B38400  38400U
#define B57600  57600U
#define B115200 115200U
#define B230400 230400U

speed_t cfgetispeed(const struct termios* attributes);
speed_t cfgetospeed(const struct termios* attributes);
int cfsetispeed(struct termios* attributes, speed_t speed);
int cfsetospeed(struct termios* attributes, speed_t speed);

int tcgetattr(int descriptor, struct termios* attributes);
int tcsetattr(int descriptor, int action, const struct termios* attributes);
int tcdrain(int descriptor);
int tcflush(int descriptor, int selector);
int tcgetpgrp(int descriptor);
int tcgetsid(int descriptor);
int tcsetpgrp(int descriptor, int process_group);
