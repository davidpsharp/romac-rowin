/*
 * net.m
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The network's state for RISC OS's Configure (macOS).
 *
 * RISC OS on Linux's rol-netd rewrites /riscos/net/status every two seconds
 * (key=value lines: interface, type, mac, link, state, address, netmask,
 * gateway, dns, lease, rx, tx, ssid, signal, freq, interfaces, hostname,
 * message, time), which Configure's Linux network plug-in shows and
 * !NetWatch follows (RISC OS's name servers, Inet$Resolvers, from dns=).
 * Here macOS runs the network, so this writes the same file from what
 * macOS says: its primary interface, router and name servers
 * (SystemConfiguration), the interface's address, mask, hardware address
 * and byte counts (getifaddrs), and for Wi-Fi the signal (CoreWLAN; the
 * network's name only where macOS lets this program see it). Settings
 * written to /riscos/net/config are left: the Mac's own are used, as the
 * message says. A Wi-Fi scan request gets an empty list.
 */
#import <CoreWLAN/CoreWLAN.h>
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runway.h"

static char dir[1024];

static void put_file(const char *leaf, const char *text)
{
	char p[1100], tmp[1100];
	snprintf(p, sizeof p, "%s/%s", dir, leaf);
	snprintf(tmp, sizeof tmp, "%s/.%s", dir, leaf);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fputs(text, f);
	fclose(f);
	rename(tmp, p);
}

static void cstr(CFStringRef s, char *out, size_t n)
{
	out[0] = 0;
	if (s && CFGetTypeID(s) == CFStringGetTypeID())
		CFStringGetCString(s, out, (CFIndex)n, kCFStringEncodingUTF8);
}

/* an interface that is up with a link (the list in Configure's narrow
   field: not every Thunderbolt port) */
static bool if_running(const char *name)
{
	struct ifaddrs *ia;
	bool r = false;
	if (getifaddrs(&ia))
		return false;
	for (struct ifaddrs *p = ia; p; p = p->ifa_next)
		if (!strcmp(p->ifa_name, name) && (p->ifa_flags & IFF_UP) && (p->ifa_flags & IFF_RUNNING) &&
		    p->ifa_addr && p->ifa_addr->sa_family == AF_INET)
			r = true;
	freeifaddrs(ia);
	return r;
}

static void status(SCDynamicStoreRef store)
{
	char ifn[32] = "", gw[64] = "", dns[256] = "", type[16] = "", all[256] = "", svc[64] = "";
	CFDictionaryRef g = SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/IPv4"));
	if (g) {
		cstr(CFDictionaryGetValue(g, CFSTR("PrimaryInterface")), ifn, sizeof ifn);
		cstr(CFDictionaryGetValue(g, CFSTR("Router")), gw, sizeof gw);
		cstr(CFDictionaryGetValue(g, CFSTR("PrimaryService")), svc, sizeof svc);
		CFRelease(g);
	}
	/* the DHCP lease's time left: its start and option 51 (seconds) */
	long lease = 0;
	if (svc[0]) {
		CFStringRef k = CFStringCreateWithFormat(NULL, NULL, CFSTR("State:/Network/Service/%s/DHCP"), svc);
		CFDictionaryRef h = SCDynamicStoreCopyValue(store, k);
		CFRelease(k);
		if (h) {
			CFDateRef st = CFDictionaryGetValue(h, CFSTR("LeaseStartTime"));
			CFDataRef o = CFDictionaryGetValue(h, CFSTR("Option_51"));
			if (st && o && CFGetTypeID(o) == CFDataGetTypeID() && CFDataGetLength(o) == 4) {
				const UInt8 *b = CFDataGetBytePtr(o);
				double len = (double)((uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]);
				double left = CFDateGetAbsoluteTime(st) + len - CFAbsoluteTimeGetCurrent();
				lease = left > 0 ? (long)left : 0;
			}
			CFRelease(h);
		}
	}
	char domain[256] = "";
	CFDictionaryRef d = SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/DNS"));
	if (d) {
		CFArrayRef a = CFDictionaryGetValue(d, CFSTR("ServerAddresses"));
		for (CFIndex i = 0; a && i < CFArrayGetCount(a); i++) {
			char s[64];
			cstr(CFArrayGetValueAtIndex(a, i), s, sizeof s);
			/* RISC OS's resolver takes IPv4 addresses */
			if (s[0] && !strchr(s, ':') && strlen(dns) + strlen(s) + 2 < sizeof dns) {
				if (dns[0])
					strcat(dns, " ");
				strcat(dns, s);
			}
		}
		/* the network's domain name (RISC OS 5.31-32's !NetWatch puts it
		   in Inet$LocalDomain, as RISC OS's own DHCP does): the one DHCP
		   gave, or else the first search domain */
		CFStringRef dn = CFDictionaryGetValue(d, CFSTR("DomainName"));
		CFArrayRef sd = CFDictionaryGetValue(d, CFSTR("SearchDomains"));
		if (dn && CFGetTypeID(dn) == CFStringGetTypeID())
			cstr(dn, domain, sizeof domain);
		else if (sd && CFGetTypeID(sd) == CFArrayGetTypeID() && CFArrayGetCount(sd) > 0)
			cstr(CFArrayGetValueAtIndex(sd, 0), domain, sizeof domain);
		CFRelease(d);
	}
	/* Wi-Fi or wired, and the network interfaces there are */
	bool wifi = false;
	CFArrayRef ifs = SCNetworkInterfaceCopyAll();
	for (CFIndex i = 0; ifs && i < CFArrayGetCount(ifs); i++) {
		SCNetworkInterfaceRef n = CFArrayGetValueAtIndex(ifs, i);
		char b[32];
		cstr(SCNetworkInterfaceGetBSDName(n), b, sizeof b);
		CFStringRef t = SCNetworkInterfaceGetInterfaceType(n);
		bool w = t && CFEqual(t, kSCNetworkInterfaceTypeIEEE80211);
		bool e = t && CFEqual(t, kSCNetworkInterfaceTypeEthernet);
		if (!b[0] || (!w && !e) || !if_running(b))
			continue;
		if (strlen(all) + strlen(b) + 2 < sizeof all) {
			if (all[0])
				strcat(all, " ");
			strcat(all, b);
		}
		if (!strcmp(b, ifn))
			wifi = w;
	}
	if (ifs)
		CFRelease(ifs);
	if (ifn[0])
		snprintf(type, sizeof type, "%s", wifi ? "wifi" : "wired");

	char addr[64] = "", mask[64] = "", mac[32] = "00:00:00:00:00:00";
	unsigned long long rx = 0, tx = 0;
	bool up = false;
	struct ifaddrs *ia;
	if (ifn[0] && getifaddrs(&ia) == 0) {
		for (struct ifaddrs *p = ia; p; p = p->ifa_next) {
			if (strcmp(p->ifa_name, ifn) || !p->ifa_addr)
				continue;
			if (p->ifa_addr->sa_family == AF_INET && !addr[0]) {
				inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, addr, sizeof addr);
				if (p->ifa_netmask)
					inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_netmask)->sin_addr, mask, sizeof mask);
			} else if (p->ifa_addr->sa_family == AF_LINK) {
				struct sockaddr_dl *l = (struct sockaddr_dl *)p->ifa_addr;
				const unsigned char *m = (const unsigned char *)LLADDR(l);
				if (l->sdl_alen == 6)
					snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
				if (p->ifa_data) {
					struct if_data *id = p->ifa_data;
					rx = id->ifi_ibytes;
					tx = id->ifi_obytes;
				}
				up = (p->ifa_flags & IFF_UP) && (p->ifa_flags & IFF_RUNNING);
			}
		}
		freeifaddrs(ia);
	}

	char ssid[100] = "", sig[16] = "", freq[16] = "";
	if (wifi) {
		@autoreleasepool {
			CWInterface *w = [CWWiFiClient sharedWiFiClient].interface;
			/* the name needs Location Services' permission; joined
			   without it, the network still has a signal */
			if (w.ssid)
				snprintf(ssid, sizeof ssid, "%s", w.ssid.UTF8String);
			else if (w.rssiValue)
				snprintf(ssid, sizeof ssid, "(hidden)");
			if (w.rssiValue)
				snprintf(sig, sizeof sig, "%ld", (long)w.rssiValue);
			CWChannel *c = w.wlanChannel;
			if (c) {
				/* the channel's centre frequency in MHz, as Linux gives it */
				long ch = (long)c.channelNumber, mhz = 0;
				if (c.channelBand == kCWChannelBand2GHz)
					mhz = ch == 14 ? 2484 : 2407 + 5 * ch;
				else if (c.channelBand == kCWChannelBand5GHz)
					mhz = 5000 + 5 * ch;
				else
					mhz = 5950 + 5 * ch;
				snprintf(freq, sizeof freq, "%ld", mhz);
			}
		}
	}

	char host[64] = "riscos";
	gethostname(host, sizeof host);
	char *dot = strchr(host, '.');
	if (dot)
		*dot = 0;

	char s[2048];
	snprintf(s, sizeof s,
		 "interface=%s\ntype=%s\nmac=%s\nlink=%s\nstate=%s\nmode=dhcp\naddress=%s\nnetmask=%s\n"
		 "gateway=%s\ndns=%s\nlease=%ld\nrx=%llu\ntx=%llu\nssid=%s\nsignal=%s\nfreq=%s\n"
		 "interfaces=%s\nhostname=%s\ndomain=%s\nmessage=%s\ntime=%ld\n",
		 ifn, type, mac, up ? "up" : "down", !ifn[0] ? "nolink" : addr[0] ? "configured" : "dhcp",
		 addr, addr[0] ? mask : "", gw, dns, lease, rx, tx, ssid, sig, freq, all, host, addr[0] ? domain : "",
		 "macOS runs the network: set it up in System Settings", (long)time(NULL));
	put_file("status", s);
}

static void *watch(void *arg)
{
	(void)arg;
	pthread_setname_np("runway network");
	SCDynamicStoreRef store = SCDynamicStoreCreate(NULL, CFSTR("runway"), NULL, NULL);
	char req[1100];
	snprintf(req, sizeof req, "%s/request", dir);
	for (;;) {
		@autoreleasepool {
			if (store)
				status(store);
		}
		/* a Wi-Fi scan: macOS chooses the network */
		if (access(req, F_OK) == 0) {
			unlink(req);
			put_file("scan", "# 0 networks\n");
		}
		sleep(2);
	}
	return NULL;
}

void net_init(const char *riscos_dir)
{
	snprintf(dir, sizeof dir, "%s/net", riscos_dir);
	mkdir(dir, 0755);
	char cfg[1100];
	snprintf(cfg, sizeof cfg, "%s/config", dir);
	if (access(cfg, F_OK))
		put_file("config", "interface=auto\nmode=dhcp\nhostname=riscos\nwifi_country=GB\n");
	pthread_t th;
	if (pthread_create(&th, NULL, watch, NULL) == 0)
		pthread_detach(th);
}
