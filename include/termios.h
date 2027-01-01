#ifndef _CC98_TERMIOS_H
#define _CC98_TERMIOS_H

typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned int tcflag_t;

#define NCCS 32
struct termios {
  tcflag_t c_iflag;
  tcflag_t c_oflag;
  tcflag_t c_cflag;
  tcflag_t c_lflag;
  cc_t c_line;
  cc_t c_cc[NCCS];
  speed_t c_ispeed;
  speed_t c_ospeed;
};

#define BRKINT 0000002
#define ICRNL  0000400
#define INPCK  0000020
#define ISTRIP 0000040
#define IXON   0002000
#define OPOST  0000001
#define CS8    0000060
#define ECHO   0000010
#define ICANON 0000002
#define IEXTEN 0100000
#define ISIG   0000001
#define VTIME  5
#define VMIN   6
#define TCSAFLUSH 2

int tcgetattr(int fd, struct termios *termios_p);
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p);

#endif
