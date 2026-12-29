// RT3290 0.7: WPA2 network connection, controlled by the menu bar app, that appears in macOS as Ethernet.
// 2.4 GHz, legacy rates.
// Hardware code from OpenBSD rt2860.c (ported.h). Experimental.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/network/IOOutputQueue.h>
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <sys/kpi_mbuf.h>
#include <sys/random.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include "wpa.h"
#include "aes.h"
#include <IOKit/IOUserClient.h>

typedef unsigned int u_int;
#ifndef __packed
#define __packed __attribute__((packed))
#endif
#ifndef __aligned
#define __aligned(n) __attribute__((aligned(n)))
#endif
enum ieee80211_phytype { IEEE80211_T_DS, IEEE80211_T_OFDM };
#define RT2860_RX_RING_COUNT 128
#define RT2860_PCIE (1 << 2)

struct Sc {
    volatile uint8_t *regs;
    uint32_t mac_ver, mac_rev, sc_flags;
    const uint8_t *ucode; int ucsize;
    uint8_t freq, rf24_20mhz, rf24_40mhz, patch_dac, ext_2ghz_lna, ext_5ghz_lna;
    uint8_t ntxchains, nrxchains, lna[4];
    int8_t txpow1[64], txpow2[64];
    struct { uint8_t reg, val; } rf[10];
    struct { const char *dv_xname; } sc_dev;
};
#define rt2860_softc Sc

#include "rt2860reg.h"
#include "firmware.h"

#undef RAL_READ
#undef RAL_WRITE
#undef RAL_BARRIER_WRITE
#undef RAL_BARRIER_READ_WRITE
#undef RAL_WRITE_REGION_1
#undef RAL_SET_REGION_4
#define RAL_READ(sc, r)        OSReadLittleInt32((sc)->regs, (r))
#define RAL_WRITE(sc, r, v)    do { OSWriteLittleInt32((sc)->regs, (r), (v)); __sync_synchronize(); } while (0)
#define RAL_BARRIER_WRITE(sc)      __sync_synchronize()
#define RAL_BARRIER_READ_WRITE(sc) __sync_synchronize()
#define RAL_WRITE_REGION_1(sc, off, p, n) \
    do { for (int _i = 0; _i < (n); _i++) (sc)->regs[(off) + _i] = (p)[_i]; } while (0)
#define RAL_SET_REGION_4(sc, off, v, n) \
    do { for (int _i = 0; _i < (n); _i++) RAL_WRITE(sc, (off) + _i * 4, v); } while (0)
#undef DELAY
#define DELAY(us) IODelay(us)
#define printf    IOLog
#define DPRINTF(x)
#define nitems(a) (sizeof(a) / sizeof((a)[0]))
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#define KASSERT(x)

#include "ported.h"

#define NRX    RT2860_RX_RING_COUNT
#define BUFSZ  4096
#define NTX    64
#define TXSZ   2048
struct Net { char ssid[33]; uint8_t bssid[6], channel, group, psk, ht; };

struct Dma { IOBufferMemoryDescriptor *mem; IODMACommand *cmd; uint8_t *va; uint32_t pa; };

static bool dmaAlloc(Dma &d, size_t size) {
    d.mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIOMemoryPhysicallyContiguous | kIODirectionInOut, size, 0xFFFFF000ULL);
    if (!d.mem || d.mem->prepare() != kIOReturnSuccess) return false;
    d.va = (uint8_t *)d.mem->getBytesNoCopy();
    bzero(d.va, size);
    d.cmd = IODMACommand::withSpecification(kIODMACommandOutputHost32, 32, 0,
        IODMACommand::kMapped, 0, 1);
    if (!d.cmd || d.cmd->setMemoryDescriptor(d.mem) != kIOReturnSuccess) return false;
    IODMACommand::Segment32 seg; UInt64 off = 0; UInt32 n = 1;
    if (d.cmd->gen32IOVMSegments(&off, &seg, &n) != kIOReturnSuccess || seg.fLength < size)
        return false;
    d.pa = seg.fIOVMAddr;
    return true;
}

class RT3290Scan : public IOEthernetController {
    OSDeclareDefaultStructors(RT3290Scan)
public:
    bool start(IOService *provider) override;
    bool createWorkLoop() override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn getHardwareAddress(IOEthernetAddress *a) override;
    IOReturn enable(IONetworkInterface *) override { return kIOReturnSuccess; }
    IOReturn disable(IONetworkInterface *) override { return kIOReturnSuccess; }
    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
    UInt32 outputPacket(mbuf_t m, void *param) override;
    void systemWillShutdown(IOOptionBits specifier) override;
    IOReturn setProperties(OSObject *properties) override;
    void run();
private:
    IOPCIDevice *pci;
    IOMemoryMap *map;
    IOWorkLoop *loop;
    IOEthernetInterface *netif;
    IONetworkMedium *medium;
    IOLock *txLock;
    Sc sc;
    Dma ring, bufs[NRX], txring, txbufs[NTX];
    Net nets[48];
    char ssid[33], newSsid[33];
    uint8_t pmk[32], newPmk[32];
    volatile bool wantScan, wantJoin, wantLeave;
    int nseen, rxIdx, frames, txIdx;
    uint8_t mac[6], bssid[6], group[4], akms[8];
    int target, nakm, authStatus, assocStatus;
    volatile bool connected, stopping, kicked;
    // keys and counters
    uint8_t ptk[48], anonce[32], snonce[32], lastReplay[8];
    bool havePtk;
    Aes pairAes, groupAes[4];
    bool groupSet[4];
    uint64_t txPn, rxPn[17], groupPn[4];
    uint8_t key[512];
    int keyLen;
    uint8_t plain[BUFSZ];
    uint32_t rxPackets, txPackets, badMic;
    uint8_t tune[8][2];
    int signal, rxPhy;
    bool useHt;
    void deliver(const uint8_t *da, const uint8_t *sa, const uint8_t *llc, int n);

    void readRsn(const uint8_t *ie, unsigned n);
    void drain(int chan);
    void handleData(const uint8_t *f, unsigned len, bool pad);
    void handleKey();
    bool installGroup(const uint8_t *e, int n);
    bool transmit(const uint8_t *hdr, int hlen, const uint8_t *body, int blen, bool data, bool encrypt);
    void sendMgmt(uint8_t subtype, const uint8_t *body, int blen);
    void sendData(const uint8_t *dst, const uint8_t *llc, int len, bool encrypt);
    void sendKey(uint16_t info, const uint8_t *replay, const uint8_t *nonce,
                 const uint8_t *data, int dlen, bool encrypt);
    bool join();
    void scan();
    void publish();
    bool connectSaved();
    void leave();
    void state(const char *s) { setProperty("State", s); IOLog("RT3290Scan: %s\n", s); }
    void link(bool up);
};
OSDefineMetaClassAndStructors(RT3290Scan, IOEthernetController)

static void scanThread(void *arg, wait_result_t) {
    ((RT3290Scan *)arg)->run();
    thread_terminate(current_thread());
}

bool RT3290Scan::createWorkLoop() {
    if (!loop) loop = IOWorkLoop::workLoop();
    return loop != 0;
}
IOWorkLoop *RT3290Scan::getWorkLoop() const { return loop; }

bool RT3290Scan::start(IOService *provider) {
    if (!IOEthernetController::start(provider)) return false;
    pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return false;
    pci->setMemoryEnable(true);
    pci->setBusMasterEnable(true);
    map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    txLock = IOLockAlloc();
    if (!map || !txLock) return false;
    retain();
    thread_t t;
    if (kernel_thread_start(scanThread, this, &t) != KERN_SUCCESS) return false;
    thread_deallocate(t);
    return true;
}

IOReturn RT3290Scan::getHardwareAddress(IOEthernetAddress *a) {
    memcpy(a->bytes, mac, 6);
    return kIOReturnSuccess;
}

void RT3290Scan::systemWillShutdown(IOOptionBits specifier) {
    stopping = true; connected = false;
    if (sc.regs) {
        RAL_WRITE(&sc, RT2860_MAC_SYS_CTRL, 0);
        RAL_WRITE(&sc, RT2860_WPDMA_GLO_CFG, RAL_READ(&sc, RT2860_WPDMA_GLO_CFG) & 0xff0);
        pci->setBusMasterEnable(false);
    }
    IOEthernetController::systemWillShutdown(specifier);
}

IOReturn RT3290Scan::setProperties(OSObject *properties) {
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (!d) return kIOReturnBadArgument;
    // only the person logged in at this Mac (or an administrator) may change networks
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
        IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    OSString *name = OSDynamicCast(OSString, d->getObject("SSID"));
    OSData *k = OSDynamicCast(OSData, d->getObject("PMK"));
    if (name && k && k->getLength() == 32 && name->getLength() > 0 && name->getLength() <= 32) {
        IOLockLock(txLock);
        strlcpy(newSsid, name->getCStringNoCopy(), sizeof(newSsid));
        memcpy(newPmk, k->getBytesNoCopy(), 32);
        wantJoin = true;
        IOLockUnlock(txLock);
        return kIOReturnSuccess;
    }
    if (d->getObject("Scan")) { wantScan = true; return kIOReturnSuccess; }
    if (d->getObject("Disconnect")) { wantLeave = true; return kIOReturnSuccess; }
    return kIOReturnUnsupported;
}

void RT3290Scan::readRsn(const uint8_t *ie, unsigned n) {
    // version(2) group(4) pairwise count(2) list, AKM count(2) list
    if (n < 8) return;
    nakm = 0;
    memcpy(group, ie + 2, 4);
    unsigned p = 8 + 4 * (ie[6] | ie[7] << 8);
    if (p + 2 > n) return;
    unsigned c = ie[p] | ie[p + 1] << 8;
    for (p += 2; c && p + 4 <= n && nakm < 8; c--, p += 4)
        akms[nakm++] = ie[p + 3];      // 2 = WPA2 password, 8 = WPA3
}

// Copy header and body into a transmit buffer, encrypting if asked, and hand it to the card.
bool RT3290Scan::transmit(const uint8_t *hdr, int hlen, const uint8_t *body, int blen,
                          bool data, bool encrypt) {
    if (hlen + blen + 16 + (int)sizeof(struct rt2860_txwi) > TXSZ) return false;
    IOLockLock(txLock);
    int next = (txIdx + 1) % NTX;
    if (stopping || next == (int)(RAL_READ(&sc, RT2860_TX_DTX_IDX(5)) % NTX)) {
        IOLockUnlock(txLock);
        return false;                     // ring full
    }
    struct rt2860_txwi *wi = (struct rt2860_txwi *)txbufs[txIdx].va;
    uint8_t *f = txbufs[txIdx].va + sizeof(*wi);
    bzero(wi, sizeof(*wi));
    memcpy(f, hdr, hlen);
    int n = hlen;
    if (encrypt) {
        uint64_t pn = ++txPn;
        uint8_t *c = f + n;
        c[0] = pn; c[1] = pn >> 8; c[2] = 0; c[3] = 0x20;
        c[4] = pn >> 16; c[5] = pn >> 24; c[6] = pn >> 32; c[7] = pn >> 40;
        n += 8;
        uint8_t nonce[13] = { 0 }, aad[22];
        memcpy(nonce + 1, f + 10, 6);
        for (int k = 0; k < 6; k++) nonce[7 + k] = pn >> (40 - 8 * k);
        aad[0] = f[0] & 0x8f; aad[1] = (f[1] & 0xc7) | 0x40;
        memcpy(aad + 2, f + 4, 18); aad[20] = f[22] & 0x0f; aad[21] = 0;
        memcpy(f + n, body, blen);
        ccm(pairAes, true, nonce, aad, 22, f + n, blen, f + n + blen);
        n += blen + 8;
    } else {
        memcpy(f + n, body, blen);
        n += blen;
    }
    wi->xflags = RT2860_TX_NSEQ | RT2860_TX_ACK;
    wi->wcid = 0xff;
    wi->len = n | (1 << RT2860_TX_PID_SHIFT);
    wi->phy = !data ? RT2860_PHY_CCK : useHt ? (RT2860_PHY_HT | 4) : (RT2860_PHY_OFDM | 4);
    wi->txop = RT2860_TX_TXOP_BACKOFF;

    struct rt2860_txd *d = &((struct rt2860_txd *)txring.va)[txIdx];
    bzero(d, sizeof(*d));
    d->sdp0 = txbufs[txIdx].pa;
    d->sdl0 = (sizeof(*wi) + n) | RT2860_TX_LS0;
    d->flags = RT2860_TX_QSEL_MGMT;
    __sync_synchronize();
    txIdx = next;
    RAL_WRITE(&sc, RT2860_TX_CTX_IDX(5), txIdx);
    IOLockUnlock(txLock);
    return true;
}

void RT3290Scan::sendMgmt(uint8_t subtype, const uint8_t *body, int blen) {
    uint8_t h[24] = { subtype, 0, 0x3a, 0x01 };
    memcpy(h + 4, bssid, 6); memcpy(h + 10, mac, 6); memcpy(h + 16, bssid, 6);
    transmit(h, 24, body, blen, false, false);
}

void RT3290Scan::sendData(const uint8_t *dst, const uint8_t *llc, int len, bool encrypt) {
    uint8_t h[24] = { 0x08, (uint8_t)(encrypt ? 0x41 : 0x01), 0x2c, 0x00 };
    memcpy(h + 4, bssid, 6); memcpy(h + 10, mac, 6); memcpy(h + 16, dst, 6);
    if (transmit(h, 24, llc, len, true, encrypt)) txPackets++;
}

// Ethernet packet from macOS -> Wi-Fi frame
UInt32 RT3290Scan::outputPacket(mbuf_t m, void *) {
    size_t len = mbuf_pkthdr_len(m);
    uint8_t eth[1600];
    if (connected && len >= 14 && len <= 1514 && !mbuf_copydata(m, 0, len, eth)) {
        uint8_t llc[1600] = { 0xaa, 0xaa, 3, 0, 0, 0 };
        llc[6] = eth[12]; llc[7] = eth[13];
        memcpy(llc + 8, eth + 14, len - 14);
        sendData(eth, llc, (int)len - 6, true);
    }
    freePacket(m);
    return kIOReturnOutputSuccess;
}

void RT3290Scan::sendKey(uint16_t info, const uint8_t *replay, const uint8_t *nonce,
                         const uint8_t *data, int dlen, bool encrypt) {
    uint8_t b[8 + 99 + 32] = { 0xaa, 0xaa, 3, 0, 0, 0, 0x88, 0x8e };
    uint8_t *e = b + 8, h[20];
    int n = 99 + dlen;
    e[0] = 2; e[1] = 3; e[3] = n - 4;
    e[4] = 2; e[5] = info >> 8; e[6] = info & 0xff;
    memcpy(e + 9, replay, 8);
    if (nonce) memcpy(e + 17, nonce, 32);
    e[98] = dlen;
    if (dlen) memcpy(e + 99, data, dlen);
    hmacSha1(ptk, 16, e, n, h);
    memcpy(e + 81, h, 16);
    sendData(bssid, b, 8 + n, encrypt);
}

// Find the shared (broadcast) key inside the wrapped key data and install it.
bool RT3290Scan::installGroup(const uint8_t *e, int n) {
    int dlen = e[97] << 8 | e[98];
    if (dlen < 24 || dlen % 8 || 99 + dlen > n || dlen > 256) return false;
    uint8_t kd[256];
    if (!keyUnwrap(ptk + 16, e + 99, dlen / 8 - 1, kd)) return false;
    int total = dlen - 8;
    for (int i = 0; i + 2 <= total && i + 2 + kd[i + 1] <= total; i += 2 + kd[i + 1]) {
        if (kd[i] == 0xdd && kd[i + 1] >= 22 && kd[i + 2] == 0 && kd[i + 3] == 0x0f &&
            kd[i + 4] == 0xac && kd[i + 5] == 1) {
            int id = kd[i + 6] & 3;
            aesInit(groupAes[id], kd + i + 8);
            if (!groupSet[id]) groupPn[id] = 0;
            groupSet[id] = true;
            return true;
        }
    }
    return false;
}

void RT3290Scan::handleKey() {
    int n = keyLen; keyLen = 0;
    if (n < 99) return;
    uint16_t info = key[5] << 8 | key[6];
    uint8_t mic[16], h[20];
    if ((info & 0x0188) == 0x0088) {                 // handshake message 1
        if (connected) { kicked = true; return; }    // key change: simply rejoin
        memcpy(anonce, key + 17, 32);
        derivePtk(pmk, bssid, mac, anonce, snonce, ptk);
        havePtk = true;
        uint8_t rsn[22] = { 48, 20, 1, 0,  0, 0, 0, 0,  1, 0, 0x00, 0x0f, 0xac, 4,
                            1, 0, 0x00, 0x0f, 0xac, 2,  0, 0 };
        memcpy(rsn + 4, group, 4);
        sendKey(0x010a, key + 9, snonce, rsn, sizeof(rsn), false);
        return;
    }
    if (!havePtk || !(info & 0x0100)) return;
    memcpy(mic, key + 81, 16); bzero(key + 81, 16);
    hmacSha1(ptk, 16, key, n, h);
    if (memcmp(mic, h, 16)) { badMic++; return; }
    if (connected && memcmp(key + 9, lastReplay, 8) <= 0) return;   // old message
    if (info & 0x0008) {                             // message 3
        if (memcmp(anonce, key + 17, 32) || !installGroup(key, n)) return;
        sendKey(0x030a, key + 9, 0, 0, 0, false);   // message 4 is sent in the clear
        if (!connected) {
            IOSleep(20);                             // let message 4 go out unencrypted
            aesInit(pairAes, ptk + 32);
            txPn = 0; bzero(rxPn, sizeof(rxPn));
            connected = true;
        }
    } else {                                         // router is changing the shared key
        if (!connected || !installGroup(key, n)) return;
        sendKey(0x0302, key + 9, 0, 0, 0, true);
    }
    memcpy(lastReplay, key + 9, 8);
}

// Wi-Fi data frame from the router -> EAPOL handling or Ethernet packet for macOS
void RT3290Scan::handleData(const uint8_t *f, unsigned len, bool pad) {
    if ((f[1] & 3) != 2 || (f[1] & 0x04) || (f[22] & 0x0f) || (f[0] & 0x40)) return;
    bool mine = !memcmp(f + 4, mac, 6), group_ = f[4] & 1;
    if (!mine && !group_) return;
    if (group_ && !memcmp(f + 16, mac, 6)) return;   // our own broadcast echoed back
    bool qos = f[0] & 0x80;
    unsigned hl = qos ? 26 : 24, off = hl + (pad && qos ? 2 : 0);
    const uint8_t *p = f + off;
    int n = (int)len - (int)hl;
    if (n < 8 || off + n > BUFSZ - 32) return;

    if (f[1] & 0x40) {                               // encrypted
        if (!connected || n < 16 || !(p[3] & 0x20)) return;
        int id = p[3] >> 6;
        if (group_ && !groupSet[id]) return;
        uint64_t pn = (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[4] << 16 |
                      (uint64_t)p[5] << 24 | (uint64_t)p[6] << 32 | (uint64_t)p[7] << 40;
        uint64_t &last = group_ ? groupPn[id] : rxPn[qos ? (f[24] & 0x0f) : 16];
        if (pn <= last) return;
        uint8_t nonce[13], aad[24], tag[8];
        nonce[0] = qos ? (f[24] & 0x0f) : 0;
        memcpy(nonce + 1, f + 10, 6);
        for (int k = 0; k < 6; k++) nonce[7 + k] = pn >> (40 - 8 * k);
        aad[0] = f[0] & 0x8f; aad[1] = (f[1] & 0xc7) | 0x40;
        memcpy(aad + 2, f + 4, 18); aad[20] = f[22] & 0x0f; aad[21] = 0;
        int al = 22;
        if (qos) { aad[22] = f[24] & 0x0f; aad[23] = 0; al = 24; }
        n -= 16;
        memcpy(plain, p + 8, n);
        memcpy(tag, p + 8 + n, 8);
        if (!ccm(group_ ? groupAes[id] : pairAes, false, nonce, aad, al, plain, n, tag)) { badMic++; return; }
        last = pn;
    } else {
        memcpy(plain, p, n);
    }

    if (qos && (f[24] & 0x80)) {                      // several packets in one frame
        if (!(f[1] & 0x40)) return;
        for (int o = 0; o + 14 <= n;) {
            int sl = plain[o + 12] << 8 | plain[o + 13];
            if (sl < 8 || o + 14 + sl > n) return;
            const uint8_t *llc = plain + o + 14;
            if (!(llc[6] == 0x88 && llc[7] == 0x8e)) deliver(plain + o, plain + o + 6, llc, sl);
            o += (14 + sl + 3) & ~3;
        }
        return;
    }
    static const uint8_t snap[] = { 0xaa, 0xaa, 3, 0, 0, 0 };
    if (n < 8 || memcmp(plain, snap, 6)) return;
    if (plain[6] == 0x88 && plain[7] == 0x8e) {      // EAPOL
        const uint8_t *e = plain + 8;
        int kl = n - 8;
        if (kl >= 99 && e[1] == 3) {
            int real = 4 + (e[2] << 8 | e[3]);
            if (real >= 99 && real <= kl && real <= (int)sizeof(key)) { memcpy(key, e, real); keyLen = real; }
        }
        return;
    }
    if (f[1] & 0x40) deliver(f + 4, f + 16, plain, n);   // never pass unencrypted traffic up
}

void RT3290Scan::deliver(const uint8_t *da, const uint8_t *sa, const uint8_t *llc, int n) {
    static const uint8_t snap[] = { 0xaa, 0xaa, 3, 0, 0, 0 };
    if (!netif || n < 8 || memcmp(llc, snap, 6)) return;
    unsigned total = 14 + n - 8;
    if (total > 1514) return;
    mbuf_t m = allocatePacket(total);
    if (!m) return;
    uint8_t eth[14];
    memcpy(eth, da, 6); memcpy(eth + 6, sa, 6); eth[12] = llc[6]; eth[13] = llc[7];
    if (mbuf_copyback(m, 0, 14, eth, MBUF_DONTWAIT) ||
        mbuf_copyback(m, 14, n - 8, llc + 8, MBUF_DONTWAIT)) { freePacket(m); return; }
    netif->inputPacket(m, total);
    rxPackets++;
}

void RT3290Scan::drain(int chan) {
    struct rt2860_rxd *rxd = (struct rt2860_rxd *)ring.va;
    for (int guard = 0; guard < NRX; guard++) {
        struct rt2860_rxd *d = &rxd[rxIdx];
        __sync_synchronize();
        if (!(d->sdl0 & RT2860_RX_DDONE)) return;
        const uint8_t *b = bufs[rxIdx].va;
        const struct rt2860_rxwi *wi = (const struct rt2860_rxwi *)b;
        const uint8_t *f = b + sizeof(*wi);
        unsigned len = wi->len & 0xfff;
        frames++;
        // beacon (0x80) or probe response (0x50): remember the network
        if (len >= 38 && len <= BUFSZ - sizeof(*wi) && (f[0] == 0x80 || f[0] == 0x50)) {
            char name[33] = {};
            int ch = chan, psk = 0, grp = 0, ht = 0;
            for (unsigned i = 36; i + 2 <= len && i + 2 + f[i + 1] <= len; i += 2 + f[i + 1]) {
                unsigned n = f[i + 1];
                if (f[i] == 0 && n <= 32) memcpy(name, f + i + 2, n);
                if (f[i] == 3 && n == 1) ch = f[i + 2];
                if (f[i] == 45) ht = 1;
                if (f[i] == 48) {
                    uint8_t keep[4]; memcpy(keep, group, 4);
                    bzero(group, sizeof(group));
                    readRsn(f + i + 2, n);
                    grp = group[3];
                    memcpy(group, keep, 4);     // don't disturb the current connection
                    for (int k = 0; k < nakm; k++) if (akms[k] == 2) psk = 1;
                }
            }
            if (name[0] && ch >= 1 && ch <= 11) {
                int k = 0;
                while (k < nseen && strncmp(nets[k].ssid, name, 33)) k++;
                if (k < 48) {
                    if (k == nseen) nseen++;
                    strlcpy(nets[k].ssid, name, 33);
                    memcpy(nets[k].bssid, f + 16, 6);
                    nets[k].channel = ch; nets[k].psk = psk; nets[k].group = grp; nets[k].ht = ht;
                }
            }
        }
        if (target && len >= 24 && len <= BUFSZ - sizeof(*wi) - 4 && !memcmp(f + 10, bssid, 6)) {
            bool mine = !memcmp(f + 4, mac, 6);
            if (mine && len >= 30 && f[0] == 0xb0 && f[26] == 2 && f[27] == 0) authStatus = f[28] | f[29] << 8;
            if (mine && len >= 28 && f[0] == 0x10) assocStatus = f[26] | f[27] << 8;
            if ((f[0] == 0xc0 || f[0] == 0xa0) && (mine || (f[4] & 1))) kicked = true;
            if (mine && (f[0] & 0x0c) == 0x08) { signal = -12 - sc.lna[0] - wi->rssi[0]; rxPhy = wi->phy; }
            if ((f[0] & 0x0c) == 0x08) handleData(f, len, d->flags & RT2860_RX_L2PAD);
        }
        d->sdl0 = BUFSZ & 0x3fff;
        __sync_synchronize();
        RAL_WRITE(&sc, RT2860_RX_CALC_IDX, rxIdx);
        rxIdx = (rxIdx + 1) % NRX;
    }
}

// Authenticate, associate and run the password handshake.
bool RT3290Scan::join() {
    int i, t;
    connected = havePtk = kicked = false;
    bzero(group, sizeof(group)); group[0] = 0; group[1] = 0x0f; group[2] = 0xac; group[3] = 4;
    authStatus = assocStatus = -1; keyLen = 0;
    groupSet[0] = groupSet[1] = groupSet[2] = groupSet[3] = false;
    read_random(snonce, sizeof(snonce));
    const uint8_t auth[] = { 0, 0, 1, 0, 0, 0 };
    for (i = 0; i < 5 && authStatus < 0; i++) {
        sendMgmt(0xb0, auth, sizeof(auth));
        for (t = 0; t < 40 && authStatus < 0; t++) { IOSleep(5); drain(target); }
    }
    if (authStatus) { setProperty("Error", "authentication"); return false; }
    kicked = false;
    uint8_t req[192]; int n = 4, len = (int)strlen(ssid);
    const uint8_t headb[] = { 0x31, 0x04, 0x0a, 0x00 };
    memcpy(req, headb, 4);
    req[n++] = 0; req[n++] = len; memcpy(req + n, ssid, len); n += len;
    const uint8_t rates[] = { 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24,
                              50, 4, 0x30, 0x48, 0x60, 0x6c };
    memcpy(req + n, rates, sizeof(rates)); n += sizeof(rates);
    uint8_t rsn[22] = { 48, 20, 1, 0,  0, 0, 0, 0,  1, 0, 0x00, 0x0f, 0xac, 4,
                        1, 0, 0x00, 0x0f, 0xac, 2,  0, 0 };
    memcpy(rsn + 4, group, 4);
    memcpy(req + n, rsn, sizeof(rsn)); n += sizeof(rsn);
    if (useHt) {
        // HT capabilities: 20 MHz, short guard interval, one stream (MCS 0-7)
        uint8_t ht[28] = { 45, 26, 0x2c, 0x00, 0x00, 0xff };
        memcpy(req + n, ht, sizeof(ht)); n += sizeof(ht);
        const uint8_t wmm[] = { 0xdd, 7, 0x00, 0x50, 0xf2, 2, 0, 1, 0 };
        memcpy(req + n, wmm, sizeof(wmm)); n += sizeof(wmm);
    }
    for (i = 0; i < 5 && assocStatus < 0; i++) {
        sendMgmt(0x00, req, n);
        for (t = 0; t < 40 && assocStatus < 0; t++) {
            IOSleep(5); drain(target);
            if (keyLen) handleKey();
        }
    }
    if (assocStatus) { setProperty("Error", "association"); return false; }
    for (t = 0; t < 1600 && !connected && !kicked; t++) {
        if (keyLen) handleKey();
        IOSleep(5); drain(target);
    }
    if (!connected) setProperty("Error", "password handshake");
    return connected;
}

void RT3290Scan::scan() {
    int back = target;
    target = 0;                       // ignore traffic while off channel
    nseen = 0;
    char msg[48];
    for (int chan = 1; chan <= 11; chan++) {
        snprintf(msg, sizeof(msg), "scanning %d/11: tuning", chan);
        state(msg);
        rt5390_set_chan(&sc, chan);
        rt2860_select_chan_group(&sc, 0);
        snprintf(msg, sizeof(msg), "scanning %d/11: listening", chan);
        state(msg);
        for (int i = 0; i < 25; i++) { IOSleep(10); drain(chan); }
        publish();
    }
    target = back;
    if (back) { rt5390_set_chan(&sc, back); rt2860_select_chan_group(&sc, 0); }
    state(connected ? "connected" : "idle");
}

void RT3290Scan::publish() {
    OSArray *list = OSArray::withCapacity(48);
    for (int k = 0; list && k < nseen; k++) {
        if (!nets[k].psk || nets[k].group != 4) continue;
        OSString *o = OSString::withCString(nets[k].ssid);
        if (o) { list->setObject(o); o->release(); }
    }
    if (list) { setProperty("Networks", list); list->release(); }
    setProperty("Frames", frames, 32);
}

bool RT3290Scan::connectSaved() {
    for (int attempt = 0; attempt < 2; attempt++) {
        target = 0;
        scan();
        int k = 0;
        while (k < nseen && strncmp(nets[k].ssid, ssid, 33)) k++;
        if (k == nseen) continue;
        if (!nets[k].psk || nets[k].group != 4) { state("failed: needs WPA2 (AES)"); return false; }
        memcpy(bssid, nets[k].bssid, 6);
        useHt = nets[k].ht;
        setProperty("Mode", useHt ? "802.11n" : "802.11g");
        target = nets[k].channel;
        rt5390_set_chan(&sc, target);
        rt2860_select_chan_group(&sc, 0);
        RAL_WRITE(&sc, RT2860_MAC_BSSID_DW0,
            bssid[0] | bssid[1] << 8 | bssid[2] << 16 | (uint32_t)bssid[3] << 24);
        RAL_WRITE(&sc, RT2860_MAC_BSSID_DW1, bssid[4] | bssid[5] << 8);
        state("joining");
        if (join()) { link(true); state("connected"); return true; }
    }
    state("failed: could not join (check the password)");
    return false;
}

void RT3290Scan::leave() {
    if (connected) {
        const uint8_t bye[] = { 3, 0 };
        sendMgmt(0xc0, bye, sizeof(bye));
        IOSleep(50);
    }
    connected = false; target = 0;
    link(false);
}

void RT3290Scan::link(bool up) {
    setLinkStatus(up ? (kIONetworkLinkValid | kIONetworkLinkActive) : kIONetworkLinkValid,
                  medium, up ? 24000000 : 0);
}

#define STEP(s) do { IOLog("RT3290Scan: %s\n", s); setProperty("Step", s); IOSleep(100); } while (0)
#define FAIL(s) do { IOLog("RT3290Scan: FAILED: %s\n", s); setProperty("Error", s); goto stop; } while (0)

void RT3290Scan::run() {
    uint32_t tmp, ms = 0; uint16_t val; int i, ntries, retry = 0; uint8_t bbp;
    IOSleep(10000); // let the system finish booting first
    bzero(&sc, sizeof(sc));
    sc.regs = (volatile uint8_t *)map->getVirtualAddress();
    sc.sc_dev.dv_xname = "RT3290Scan";
    sc.ucode = rt3290_bin; sc.ucsize = rt3290_bin_len;
    sc.ntxchains = sc.nrxchains = 1;
    nseen = rxIdx = frames = 0;
    target = txIdx = 0;
    nakm = 0; netif = 0; ssid[0] = 0; wantScan = wantJoin = wantLeave = false; medium = 0; connected = stopping = false;
    txPackets = rxPackets = badMic = 0; signal = rxPhy = 0; useHt = false;

    STEP("1 read chip id");
    tmp = RAL_READ(&sc, 0x0000);
    sc.mac_ver = tmp >> 16; sc.mac_rev = tmp & 0xffff;
    IOLog("RT3290Scan: chip %04x rev %04x\n", sc.mac_ver, sc.mac_rev);
    setProperty("ChipID", tmp, 32);
    if (sc.mac_ver != 0x3290) FAIL("unexpected chip id");

    STEP("2 allocate DMA memory");
    if (!dmaAlloc(ring, NRX * sizeof(struct rt2860_rxd))) FAIL("ring allocation");
    for (i = 0; i < NRX; i++) {
        if (!dmaAlloc(bufs[i], BUFSZ)) FAIL("buffer allocation");
        struct rt2860_rxd *d = &((struct rt2860_rxd *)ring.va)[i];
        d->sdp0 = bufs[i].pa;
        d->sdl0 = BUFSZ & 0x3fff;
    }

    if (!dmaAlloc(txring, NTX * sizeof(struct rt2860_txd))) FAIL("tx ring allocation");
    for (i = 0; i < NTX; i++)
        if (!dmaAlloc(txbufs[i], TXSZ)) FAIL("tx buffer allocation");

    STEP("3 power on WLAN");
    if (rt3290_wlan_enable(&sc)) FAIL("PLL/crystal not ready");

    STEP("4 read EEPROM");
    val = rt3290_efuse_read_2(&sc, RT2860_EEPROM_FREQ_LEDS);
    sc.freq = ((val & 0xff) != 0xff) ? val & 0xff : 0;
    val = rt3290_efuse_read_2(&sc, RT2860_EEPROM_LNA);
    sc.lna[0] = (val & 0xff) != 0xff ? val & 0xff : RT3090_DEF_LNA;
    for (i = 0; i < 8; i++) {
        val = rt3290_efuse_read_2(&sc, RT2860_EEPROM_BBP_BASE + i);
        tune[i][0] = val >> 8; tune[i][1] = val & 0xff;
    }
    for (i = 0; i < 3; i++) {
        val = rt3290_efuse_read_2(&sc, RT2860_EEPROM_MAC01 + i);
        mac[2 * i] = val & 0xff; mac[2 * i + 1] = val >> 8;
    }
    for (i = 0; i < 14; i += 2) {
        val = rt3290_efuse_read_2(&sc, RT2860_EEPROM_PWR2GHZ_BASE1 + i / 2);
        sc.txpow1[i] = val & 0xff; sc.txpow1[i + 1] = val >> 8;
    }
    for (i = 0; i < 14; i++)
        if (sc.txpow1[i] < 0 || sc.txpow1[i] > 31) sc.txpow1[i] = 5;

    STEP("5 load firmware");
    RAL_WRITE(&sc, RT2860_PWR_PIN_CFG, RT2860_IO_RA_PE);
    tmp = RAL_READ(&sc, RT2860_WPDMA_GLO_CFG) & 0xff0;
    RAL_WRITE(&sc, RT2860_WPDMA_GLO_CFG, tmp);
    RAL_WRITE(&sc, RT2860_SYS_CTRL, 0xe1f);
    RAL_WRITE(&sc, RT2860_SYS_CTRL, 0xe00);
    if (rt2860_load_microcode(&sc)) FAIL("firmware did not start");

    STEP("6 reset MAC");
    RAL_WRITE(&sc, RT2860_WPDMA_RST_IDX, 0x1003f);
    RAL_WRITE(&sc, RT2860_SYS_CTRL, 0xe1f);
    RAL_WRITE(&sc, RT2860_SYS_CTRL, 0xe00);
    RAL_WRITE(&sc, RT2860_PWR_PIN_CFG, RT2860_IO_RA_PE | RT2860_IO_RF_PE);
    RAL_WRITE(&sc, RT2860_MAC_SYS_CTRL, RT2860_BBP_HRST | RT2860_MAC_SRST);
    RAL_WRITE(&sc, RT2860_MAC_SYS_CTRL, 0);
    for (i = 0; i < (int)nitems(rt2860_def_mac); i++)
        RAL_WRITE(&sc, rt2860_def_mac[i].reg, rt2860_def_mac[i].val);
    RAL_WRITE(&sc, RT2860_TX_SW_CFG0, 0x00000404);
    tmp = RAL_READ(&sc, RT2860_US_CYC_CNT);
    RAL_WRITE(&sc, RT2860_US_CYC_CNT, (tmp & ~0xff) | 0x7d);
    for (ntries = 0; ntries < 100; ntries++) {
        if (!(RAL_READ(&sc, RT2860_MAC_STATUS_REG) &
            (RT2860_RX_STATUS_BUSY | RT2860_TX_STATUS_BUSY))) break;
        IODelay(1000);
    }
    if (ntries == 100) FAIL("MAC stayed busy");

    STEP("7 baseband init");
    RAL_WRITE(&sc, RT2860_H2M_BBPAGENT, 0);
    RAL_WRITE(&sc, RT2860_H2M_MAILBOX, 0);
    rt2860_mcu_cmd(&sc, RT2860_MCU_CMD_RFRESET, 0, 0);
    IODelay(1000);
    if (rt2860_bbp_init(&sc)) FAIL("baseband did not answer");

    RAL_WRITE(&sc, RT2860_MAC_ADDR_DW0,
        mac[0] | mac[1] << 8 | mac[2] << 16 | (uint32_t)mac[3] << 24);
    RAL_WRITE(&sc, RT2860_MAC_ADDR_DW1, mac[4] | mac[5] << 8 | 0xff << 16);
    for (i = 0; i < 6; i++) { // only queue 5 (management) is ever used
        RAL_WRITE(&sc, RT2860_TX_BASE_PTR(i), txring.pa);
        RAL_WRITE(&sc, RT2860_TX_MAX_CNT(i), NTX);
        RAL_WRITE(&sc, RT2860_TX_CTX_IDX(i), 0);
    }
    RAL_WRITE(&sc, RT2860_RX_BASE_PTR, ring.pa);
    RAL_WRITE(&sc, RT2860_RX_MAX_CNT, NRX);
    RAL_WRITE(&sc, RT2860_RX_CALC_IDX, NRX - 1);
    RAL_WRITE(&sc, RT2860_MAX_LEN_CFG, 1 << 12 | 3900);   // room for A-MSDU
    RAL_WRITE(&sc, RT2860_DELAY_INT_CFG, 0);
    RAL_WRITE(&sc, RT2860_INT_MASK, 0); // we poll, no interrupts
    // clear the hardware key tables so it leaves encryption to us
    RAL_SET_REGION_4(&sc, RT2860_WCID_ENTRY(0), 0, 512);
    RAL_SET_REGION_4(&sc, RT2860_PKEY(0), 0, 2048);
    RAL_SET_REGION_4(&sc, RT2860_IVEIV(0), 0, 512);
    RAL_SET_REGION_4(&sc, RT2860_WCID_ATTR(0), 0, 256);
    RAL_SET_REGION_4(&sc, RT2860_SKEY(0, 0), 0, 8 * 32);
    RAL_SET_REGION_4(&sc, RT2860_SKEY_MODE_0_7, 0, 4);
    rt3090_set_rx_antenna(&sc, 0);

    STEP("8 radio init");
    rt5390_rf_init(&sc);
    rt2860_mcu_cmd(&sc, RT2860_MCU_CMD_SLEEP, 0x02ff, 1);
    rt2860_mcu_cmd(&sc, RT2860_MCU_CMD_WAKEUP, 0, 1);
    rt5390_rf_wakeup(&sc);
    bbp = rt2860_mcu_bbp_read(&sc, 3);
    rt2860_mcu_bbp_write(&sc, 3, bbp & ~(1 << 3 | 1 << 4));
    bbp = rt2860_mcu_bbp_read(&sc, 1);
    rt2860_mcu_bbp_write(&sc, 1, bbp & ~(1 << 3 | 1 << 4));
    rt3090_rf_setup(&sc);
    for (i = 0; i < 8; i++)
        if (tune[i][0] && tune[i][0] != 0xff)
            rt2860_mcu_bbp_write(&sc, tune[i][0], tune[i][1]);

    STEP("9 enable receive");
    tmp = RAL_READ(&sc, RT2860_WPDMA_GLO_CFG) & 0xff0;
    tmp |= RT2860_RX_DMA_EN | RT2860_TX_DMA_EN | RT2860_WPDMA_BT_SIZE64 << RT2860_WPDMA_BT_SIZE_SHIFT;
    RAL_WRITE(&sc, RT2860_WPDMA_GLO_CFG, tmp);
    RAL_WRITE(&sc, RT2860_RX_FILTR_CFG, RT2860_DROP_CRC_ERR | RT2860_DROP_PHY_ERR |
        RT2860_DROP_UC_NOME | RT2860_DROP_DUPL);
    RAL_WRITE(&sc, RT2860_MAC_SYS_CTRL, RT2860_MAC_RX_EN | RT2860_MAC_TX_EN);

    STEP("10 first scan");
    scan();
    STEP("12 creating network interface");
    {
        OSDictionary *dict = OSDictionary::withCapacity(1);
        medium = IONetworkMedium::medium(kIOMediumEthernetAuto, 24000000);
        if (!dict || !medium) FAIL("medium");
        IONetworkMedium::addMedium(dict, medium);
        publishMediumDictionary(dict);
        setCurrentMedium(medium);
        dict->release();
        if (!attachInterface((IONetworkInterface **)&netif, false)) FAIL("interface attach");
        netif->registerService();
        registerService();
    }
    link(false);
    STEP("13 ready");

    while (!stopping) {
        if (wantJoin) {
            leave();
            IOLockLock(txLock);
            memcpy(ssid, newSsid, sizeof(ssid)); memcpy(pmk, newPmk, sizeof(pmk));
            wantJoin = false;
            IOLockUnlock(txLock);
            setProperty("SSID", ssid);
            connectSaved(); retry = 0;
        }
        if (wantLeave) { wantLeave = false; leave(); ssid[0] = 0; setProperty("SSID", ""); state("idle"); }
        if (wantScan) { wantScan = false; scan(); }
        drain(target);
        if (keyLen) handleKey();
        if (ssid[0] && (kicked || !connected)) {
            if (connected || kicked) { kicked = false; connected = false; link(false); retry = 0; }
            if (++retry > 10000) { retry = 0; connectSaved(); }   // try again about every 10 s
        }
        IOSleepWithLeeway(1, 0);
        if (++ms % 2000 == 0) {
            char rate[40];
            snprintf(rate, sizeof(rate), "%s index %d",
                     (rxPhy >> 14) == 0 ? "CCK" : (rxPhy >> 14) == 1 ? "OFDM" : "HT", rxPhy & 0x7f);
            setProperty("RxRate", rate);
            char sig[24];
            snprintf(sig, sizeof(sig), "%d dBm", signal);
            setProperty("Signal", sig);
            setProperty("RxPackets", rxPackets, 32);
            setProperty("TxPackets", txPackets, 32);
            setProperty("BadMic", badMic, 32);
        }
    }
    release();
    return;

stop:
    RAL_WRITE(&sc, RT2860_MAC_SYS_CTRL, 0);
    tmp = RAL_READ(&sc, RT2860_WPDMA_GLO_CFG);
    RAL_WRITE(&sc, RT2860_WPDMA_GLO_CFG, tmp & 0xff0);
    IOSleep(100);
    pci->setBusMasterEnable(false);
    release();
}

extern "C" {
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
__attribute__((visibility("default")))
KMOD_EXPLICIT_DECL(local.RT3290Scan, "0.9", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
}
