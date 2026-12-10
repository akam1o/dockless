// The interface ioctls Java's NetworkInterface lists interfaces by, as Linux answers them for the
// interfaces netlink shows: SIOCGIFCONF (its length alone for no buffer), then by name flags, address,
// broadcast, netmask, MTU, hardware address and index, and the name by index; ENODEV for another name,
// ENOTTY on what is not a socket, EFAULT for a bad buffer
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *ip(struct sockaddr *a) { return inet_ntoa(((struct sockaddr_in *)a)->sin_addr); }

int main(void) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  struct ifconf c = {0};
  ioctl(s, SIOCGIFCONF, &c);
  printf("need=%d", c.ifc_len);
  struct ifreq rs[4];
  c.ifc_len = sizeof rs;
  c.ifc_req = rs;
  ioctl(s, SIOCGIFCONF, &c);
  int n = c.ifc_len / (int)sizeof(struct ifreq);
  printf(" got=%d\n", n);
  for (int k = 0; k < n; k++) {
    struct ifreq r;
    printf("%s %s", rs[k].ifr_name, ip(&rs[k].ifr_addr));
    strcpy(r.ifr_name, rs[k].ifr_name); ioctl(s, SIOCGIFFLAGS, &r); printf(" flags=%#x", (unsigned short)r.ifr_flags);
    strcpy(r.ifr_name, rs[k].ifr_name); ioctl(s, SIOCGIFADDR, &r); printf(" addr=%s", ip(&r.ifr_addr));
    strcpy(r.ifr_name, rs[k].ifr_name); ioctl(s, SIOCGIFBRDADDR, &r); printf(" brd=%s", ip(&r.ifr_broadaddr));
    strcpy(r.ifr_name, rs[k].ifr_name); ioctl(s, SIOCGIFNETMASK, &r); printf(" mask=%s", ip(&r.ifr_netmask));
    strcpy(r.ifr_name, rs[k].ifr_name); ioctl(s, SIOCGIFMTU, &r); printf(" mtu=%d", r.ifr_mtu);
    strcpy(r.ifr_name, rs[k].ifr_name); ioctl(s, SIOCGIFHWADDR, &r);
    unsigned char *h = (unsigned char *)r.ifr_hwaddr.sa_data;
    printf(" hw=%d,%02x:%02x:%02x:%02x:%02x:%02x", r.ifr_hwaddr.sa_family, h[0], h[1], h[2], h[3], h[4], h[5]);
    strcpy(r.ifr_name, rs[k].ifr_name); ioctl(s, SIOCGIFINDEX, &r); int i = r.ifr_ifindex;
    memset(&r, 0, sizeof r); r.ifr_ifindex = i; ioctl(s, SIOCGIFNAME, &r);
    printf(" index=%d name=%s\n", i, r.ifr_name);
  }
  struct ifreq r = {0};
  strcpy(r.ifr_name, "wlan0");
  printf("other=%s", ioctl(s, SIOCGIFFLAGS, &r) == -1 && errno == ENODEV ? "ENODEV" : "?");
  int p[2];
  pipe(p);
  strcpy(r.ifr_name, "lo");
  printf(" pipe=%s", ioctl(p[0], SIOCGIFFLAGS, &r) == -1 && errno == ENOTTY ? "ENOTTY" : "?");
  printf(" bad=%s", ioctl(s, SIOCGIFFLAGS, (void *)8) == -1 && errno == EFAULT ? "EFAULT" : "?");
  struct ifconf bc = {.ifc_len = 80, .ifc_buf = (char *)8};
  printf(" conf-bad=%s", ioctl(s, SIOCGIFCONF, &bc) == -1 && errno == EFAULT ? "EFAULT" : "?");
  printf(" conf-pipe=%s\n", ioctl(p[0], SIOCGIFCONF, &c) == -1 && errno == ENOTTY ? "ENOTTY" : "?");
  return 0;
}
