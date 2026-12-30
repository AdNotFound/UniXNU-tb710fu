// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU / SM8650Q-AB Hardware Deep Sleep Telemetry (rpmh-stats@0x0c3f0000),
// PSCI Depth Control (C4 / Cluster-D4 / Cluster-E3), and RPMh Sleep/Wake TCS
// Voter (apps_rsc drv-2 @ 0x17a20000, TCS 3..4 sleep-set, TCS 5..6 wake-set).
//
// Modelled on GuangYiDing/OPPO-Pad-Mini-macOS-Release Opd2515Lpm.cpp &
// Opd2515SleepVotes.h, adapted for SM8650Q-AB (qcom,rpmh-stats-v4 & cmd-db).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "Tb710fuA750/QcomRpmh.h"

extern "C" {
int armcpu_sleep_psci_control(int set, uint32_t value);
uint32_t armcpu_sleep_wake_after(int set, uint32_t seconds);
int32_t armcpu_sleep_set_osi(uint32_t mode);
uint32_t armcpu_sleep_force_wake_spi(int set, uint32_t intid);
uint32_t armcpu_gic_spi_status(uint32_t intid);
extern volatile uint32_t armcpu_sleep_deep[8];
}

namespace {

constexpr uint64_t kStatsPhys = 0x0c3f0000ULL;
constexpr uint32_t kStatsSize = 0x400u;
constexpr uint64_t kRscBase = 0x17a20000ULL;
constexpr uint64_t kRscSize = 0x10000ULL;
constexpr uint32_t kRscTcs = 0xd00u;
constexpr uint64_t kCmdDbBase = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize = 0x20000u;

// SM8650 live.dts cpu-idle-states:
//   0 = WFI (baseline 5 Hz poll)
//   1 = Core C4 rail-pc       (0x40000004)
//   2 = Cluster-D4 L3-off     (0x41000044)
//   3 = Cluster-E3 LLCC-off   (0x4100c344) + RPMh Sleep/Wake TCS
constexpr uint32_t kSleepStates[4] = {0u, 0x40000004u, 0x41000044u, 0x4100c344u};
constexpr uint32_t kWakeSpiPmic = 513u; // PDC pin 1 -> GIC SPI 481 -> INTID 513
constexpr uint32_t kWakeSpiTlmm = 240u; // TLMM summary -> GIC SPI 208 -> INTID 240

// RPMh TCS layout (SM8650 apps_rsc drv@2 qcom,tcs-config: active 0..2, sleep 3..4, wake 5..6).
constexpr uint32_t kActiveSets = 3u;
constexpr uint32_t kSleepSet = 3u;
constexpr uint32_t kWakeSet = 5u;
constexpr uint32_t kSetsEach = 2u;
constexpr uint32_t kPerSet = 16u;
constexpr uint32_t kMsgWrite = 8u | (1u << 16);
constexpr uint32_t kMsgAnswer = 1u << 8;
constexpr uint32_t kVoteNone = 0x40000000u;
constexpr uint32_t kVoteLow = 0x60004001u;
constexpr uint32_t kVoteHigh = 0x675edd7bu;

struct SocMode {
    uint32_t count;
    uint64_t accum;
};

struct RpmhVote {
    uint32_t addr;
    uint32_t sleepVal;
    uint32_t wakeVal;
};

struct SleepVoteTable {
    static constexpr uint32_t kCap = 32u;
    RpmhVote v[kCap];
    uint32_t count;

    void clear() { count = 0u; }
    int add(uint32_t addr, uint32_t s, uint32_t w) {
        if (!addr) return -1;
        for (uint32_t i = 0u; i < count; ++i) {
            if (v[i].addr == addr) {
                v[i].sleepVal = s;
                v[i].wakeVal = w;
                return static_cast<int>(i);
            }
        }
        if (count >= kCap) return -28;
        v[count] = {addr, s, w};
        return static_cast<int>(count++);
    }
};

IOMemoryMap *gStatsMap = nullptr;
volatile uint8_t *gStatsVa = nullptr;
IOMemoryMap *gRscMap = nullptr;
volatile uint8_t *gRscVa = nullptr;
QcomRscLayout gRscLayout = {};
bool gRpmhInited = false;
bool gRpmhReady = false;
uint32_t gCmdDbFoundBus = 0u;
uint32_t gCmdDbFoundRail = 0u;
SleepVoteTable gBusTable = {};
SleepVoteTable gFullTable = {};

volatile int gSleepDepth = 0;       // 0..3
volatile int gSleepWakeIrq = 0;     // 0=off, 1=INTID 513 (PMIC0), 2=INTID 240 (TLMM)
volatile int gSleepRpmhMode = 1;    // 0=off, 1=bus BCMs, 2=bus BCMs + xo/cx/mx/mxc rails
volatile int32_t gLastOsiRc = 0;
volatile int32_t gLastVotesRc = 0;
volatile uint32_t gVotesActive = 0u;

SocMode gBefore[3] = {};
SocMode gAfter[3] = {};
bool gHaveDelta = false;

inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0u;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(base + off) : "memory");
}

inline uint16_t le16p(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t le32p(const uint8_t *p) {
    return static_cast<uint32_t>(le16p(p)) | (static_cast<uint32_t>(le16p(p + 2)) << 16);
}

bool ensureStatsMapped() {
    if (gStatsMap && gStatsVa) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(kStatsPhys, kStatsSize);
    if (!mem) return false;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapInhibitCache);
    mem->release();
    if (!m) return false;
    gStatsMap = m;
    gStatsVa = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
    return gStatsVa != nullptr;
}

void readSocModes(SocMode out[3]) {
    if (!ensureStatsMapped()) return;
    for (uint32_t i = 0u; i < 3u; ++i) {
        const uint32_t at = 0x48u + 0x20u * i;
        out[i].count = rd32(gStatsVa, at + 4u);
        out[i].accum = static_cast<uint64_t>(rd32(gStatsVa, at + 0x18u)) |
                       (static_cast<uint64_t>(rd32(gStatsVa, at + 0x1cu)) << 32);
    }
}

uint32_t findCmdDbAddr(const uint8_t *db, size_t bytes, const char *name) {
    if (!db || bytes < 144u || le32p(db + 4u) != QCOM_CMD_DB_MAGIC) return 0u;
    uint8_t id[8] = {};
    for (unsigned i = 0u; i < 8u && name[i]; ++i) id[i] = static_cast<uint8_t>(name[i]);
    for (unsigned s = 0u; s < 8u; ++s) {
        const uint8_t *slv = db + 8u + 16u * s;
        if (!le16p(slv)) break;
        const size_t heads = 144u + le16p(slv + 2u);
        const size_t cnt = le16p(slv + 6u);
        if (heads > bytes || cnt * 24u > bytes - heads) return 0u;
        for (size_t e = 0u; e < cnt; ++e) {
            const uint8_t *ent = db + heads + 24u * e;
            bool match = true;
            for (unsigned i = 0u; i < 8u; ++i) {
                if (ent[i] != id[i]) { match = false; break; }
            }
            if (match) return le32p(ent + 16u);
        }
    }
    return 0u;
}

bool ensureRpmhInited() {
    if (gRpmhInited) return gRpmhReady;
    gRpmhInited = true;

    IODeviceMemory *dbMem = IODeviceMemory::withRange(kCmdDbBase, kCmdDbSize);
    IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapInhibitCache) : nullptr;
    if (dbMem) dbMem->release();
    uint8_t *copy = dbMap ? static_cast<uint8_t *>(IOMallocData(kCmdDbSize)) : nullptr;
    if (!dbMap || !copy) {
        if (copy) IOFreeData(copy, kCmdDbSize);
        if (dbMap) dbMap->release();
        return false;
    }
    volatile uint8_t *dbVa = reinterpret_cast<volatile uint8_t *>(dbMap->getVirtualAddress());
    for (uint32_t off = 0u; off < kCmdDbSize; off += 4u) {
        const uint32_t w = rd32(dbVa, off);
        memcpy(copy + off, &w, 4u);
    }
    dbMap->release();

    struct BusSpec { const char *name; uint32_t wake; };
    static constexpr BusSpec kBuses[] = {
        {"MC0", 0x63fd4ff5u}, {"SH0", 0x63e80fa0u}, {"ACV", kVoteNone},
        {"SN0", kVoteHigh},   {"SN1", kVoteLow},    {"SN2", kVoteHigh},
        {"SN3", kVoteHigh},   {"SN4", kVoteLow},    {"CN0", kVoteLow},
        {"CN1", kVoteLow},    {"MM0", kVoteHigh},   {"MM1", kVoteLow},
        {"QUP0", kVoteLow},   {"QUP1", kVoteLow},   {"QUP2", kVoteLow},
        {"QUP3", kVoteLow},   {"CE0", kVoteNone},   {"LP0", kVoteNone},
        {"IP0", kVoteLow},    {"CO0", kVoteLow},    {"SH1", kVoteLow},
    };
    struct RailSpec { const char *name; uint32_t sleepVal; uint32_t wakeVal; };
    static constexpr RailSpec kRails[] = {
        {"xo.lvl",  0u, 3u},
        {"mx.lvl",  0u, 7u},
        {"mxc.lvl", 0u, 7u},
        {"cx.lvl",  0u, 6u},
    };

    gBusTable.clear();
    gFullTable.clear();
    gCmdDbFoundBus = 0u;
    gCmdDbFoundRail = 0u;
    for (const auto &b : kBuses) {
        const uint32_t addr = findCmdDbAddr(copy, kCmdDbSize, b.name);
        if (addr) {
            if (gBusTable.add(addr, kVoteNone, b.wake) >= 0) ++gCmdDbFoundBus;
            (void)gFullTable.add(addr, kVoteNone, b.wake);
        }
    }
    for (const auto &r : kRails) {
        const uint32_t addr = findCmdDbAddr(copy, kCmdDbSize, r.name);
        if (addr) {
            if (gFullTable.add(addr, r.sleepVal, r.wakeVal) >= 0) ++gCmdDbFoundRail;
        }
    }
    IOFreeData(copy, kCmdDbSize);
    if (gBusTable.count == 0u) return false;

    if (gRscMap && gRscVa) {
        gRpmhReady = true;
        return true;
    }
    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscBase, kRscSize);
    gRscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (rscMem) rscMem->release();
    if (!gRscMap) return false;
    gRscVa = reinterpret_cast<volatile uint8_t *>(gRscMap->getVirtualAddress());
    gRscLayout = qcom_rsc_layout(rd32(gRscVa, 0u));
    gRpmhReady = true;
    return true;
}

void tcsSetsOff() {
    if (!gRpmhReady || !gRscVa) return;
    const QcomRscLayout &l = gRscLayout;
    for (uint32_t t = kSleepSet; t < kWakeSet + kSetsEach; ++t) {
        wr32(gRscVa, kRscTcs + l.tcs_stride * t + l.cmd_enable, 0u);
    }
}

int tcsSetsWrite(const SleepVoteTable &table) {
    if (!gRpmhReady || !gRscVa || table.count == 0u) return 0;
    const QcomRscLayout &l = gRscLayout;
    for (uint32_t t = 0u; t < kActiveSets; ++t) {
        const uint32_t at = kRscTcs + l.tcs_stride * t;
        if (rd32(gRscVa, at + l.cmd_enable) != 0u && (rd32(gRscVa, at + l.status) & 1u) == 0u) {
            return -16; // active TCS busy
        }
    }
    tcsSetsOff();
    for (uint32_t t = kSleepSet; t < kWakeSet + kSetsEach; ++t) {
        wr32(gRscVa, kRscTcs + l.tcs_stride * t + l.wait_for_cmpl, 0u);
    }
    for (uint32_t i = 0u; i < table.count; ++i) {
        for (uint32_t wake = 0u; wake < 2u; ++wake) {
            const uint32_t tcs = (wake ? kWakeSet : kSleepSet) + (i / kPerSet);
            const uint32_t cmd = kRscTcs + l.tcs_stride * tcs + l.cmd_stride * (i % kPerSet);
            wr32(gRscVa, cmd + l.cmd_msgid, kMsgWrite | (wake ? kMsgAnswer : 0u));
            wr32(gRscVa, cmd + l.cmd_addr, table.v[i].addr);
            wr32(gRscVa, cmd + l.cmd_data, wake ? table.v[i].wakeVal : table.v[i].sleepVal);
        }
    }
    for (uint32_t t = 0u; t < kSetsEach; ++t) {
        const uint32_t have = table.count > kPerSet * t ? table.count - kPerSet * t : 0u;
        const uint32_t mask = have >= kPerSet ? 0xffffu : (have ? ((1u << have) - 1u) : 0u);
        wr32(gRscVa, kRscTcs + l.tcs_stride * (kWakeSet + t) + l.wait_for_cmpl, mask);
        wr32(gRscVa, kRscTcs + l.tcs_stride * (kSleepSet + t) + l.cmd_enable, mask);
        wr32(gRscVa, kRscTcs + l.tcs_stride * (kWakeSet + t) + l.cmd_enable, mask);
    }
    return static_cast<int>(table.count);
}

int sleepDepthSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = __atomic_load_n(&gSleepDepth, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 3) return EINVAL;
    const int rc = armcpu_sleep_psci_control(1, kSleepStates[val]);
    if (rc < 0) return EIO;
    __atomic_store_n(&gSleepDepth, val, __ATOMIC_RELEASE);
    return 0;
}

int sleepWakeAfterSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(armcpu_sleep_wake_after(0, 0u));
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 86400) return EINVAL;
    (void)armcpu_sleep_wake_after(1, static_cast<uint32_t>(val));
    return 0;
}

int sleepWakeIrqSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = __atomic_load_n(&gSleepWakeIrq, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    const uint32_t spi = (val == 1) ? kWakeSpiPmic : ((val == 2) ? kWakeSpiTlmm : 0u);
    (void)armcpu_sleep_force_wake_spi(1, spi);
    __atomic_store_n(&gSleepWakeIrq, val, __ATOMIC_RELEASE);
    return 0;
}

int sleepRpmhSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = __atomic_load_n(&gSleepRpmhMode, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&gSleepRpmhMode, val, __ATOMIC_RELEASE);
    return 0;
}

int lpmStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    SocMode now[3] = {};
    readSocModes(now);
    const bool ready = ensureRpmhInited();
    const uint32_t st513 = armcpu_gic_spi_status(kWakeSpiPmic);
    const uint32_t st240 = armcpu_gic_spi_status(kWakeSpiTlmm);
    char buf[512];
    const int len = snprintf(
        buf, sizeof(buf),
        "depth=%d psci=%#x wake_s=%u wirq=%d rpmh=%d(rdy=%u bus=%u rail=%u rc=%d osi=%d) "
        "spi513=%u spi240=%u deep=(att=%u pd=%u inl=%u err=%u rc=%#x tickref=%u src=%u) "
        "aosd=%u(%llums) cxsd=%u(%llums) ddr=%u(%llums) "
        "delta=(aosd+%u cxsd+%u ddr+%u)",
        __atomic_load_n(&gSleepDepth, __ATOMIC_RELAXED),
        armcpu_sleep_deep[0],
        armcpu_sleep_wake_after(0, 0u),
        __atomic_load_n(&gSleepWakeIrq, __ATOMIC_RELAXED),
        __atomic_load_n(&gSleepRpmhMode, __ATOMIC_RELAXED),
        ready ? 1u : 0u, gCmdDbFoundBus, gCmdDbFoundRail,
        __atomic_load_n(&gLastVotesRc, __ATOMIC_RELAXED),
        __atomic_load_n(&gLastOsiRc, __ATOMIC_RELAXED),
        st513, st240,
        armcpu_sleep_deep[1], armcpu_sleep_deep[2], armcpu_sleep_deep[3],
        armcpu_sleep_deep[4], armcpu_sleep_deep[5], armcpu_sleep_deep[6], armcpu_sleep_deep[7],
        now[0].count, static_cast<unsigned long long>(now[0].accum / 19200ull),
        now[1].count, static_cast<unsigned long long>(now[1].accum / 19200ull),
        now[2].count, static_cast<unsigned long long>(now[2].accum / 19200ull),
        gHaveDelta ? (gAfter[0].count - gBefore[0].count) : 0u,
        gHaveDelta ? (gAfter[1].count - gBefore[1].count) : 0u,
        gHaveDelta ? (gAfter[2].count - gBefore[2].count) : 0u);
    if (len < 0 || static_cast<size_t>(len) >= sizeof(buf)) return EOVERFLOW;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(len) + 1u);
}

int ddrStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    if (!ensureStatsMapped()) return ENODEV;
    char buf[512];
    size_t pos = 0u;
    for (uint32_t off = 0x100u; off < 0x200u && pos + 36u < sizeof(buf); off += 0x10u) {
        const uint32_t w0 = rd32(gStatsVa, off);
        const uint32_t cnt = rd32(gStatsVa, off + 4u);
        if (w0 == 0u && cnt == 0u) continue;
        const uint64_t acc = static_cast<uint64_t>(rd32(gStatsVa, off + 8u)) |
                             (static_cast<uint64_t>(rd32(gStatsVa, off + 12u)) << 32);
        const int n = snprintf(buf + pos, sizeof(buf) - pos, "%uMHz:%u(%llums) ",
                               w0 >> 16, cnt, static_cast<unsigned long long>(acc / 19200ull));
        if (n <= 0) break;
        pos += static_cast<size_t>(n);
    }
    if (pos == 0u) {
        snprintf(buf, sizeof(buf), "empty");
        pos = 5u;
    }
    return SYSCTL_OUT(req, buf, pos + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_depth,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepDepthSysctl, "I", "SM8650 sleep depth: 0=WFI 1=C4 2=CL-D4 3=CL-E3+RPMh");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_wake_after,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepWakeAfterSysctl, "I", "Auto-wake timer seconds for sleep testing (0=off)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_wake_irq,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepWakeIrqSysctl, "I", "Hardware wake SPI: 0=off 1=PMIC(513) 2=TLMM(240)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_rpmh,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepRpmhSysctl, "I", "RPMh sleep TCS tier: 0=off 1=bus 2=bus+rails");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_lpm_stats,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, lpmStatsSysctl, "A", "SM8650 rpmh-stats aosd/cxsd/ddr and deep sleep state");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_ddr_stats,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, ddrStatsSysctl, "A", "SM8650 live DDR frequency residency from rpmh-stats");

} // namespace

// Blocking PM context (before secondary cores power off): map MMIO windows & cmd-db.
extern "C" void tb710fu_lpm_before_sleep(void) {
    (void)ensureStatsMapped();
    if (__atomic_load_n(&gSleepDepth, __ATOMIC_ACQUIRE) >= 3) {
        (void)ensureRpmhInited();
    }
    readSocModes(gBefore);
    gHaveDelta = false;
}

// Masked boot-core context (secondary cores already CPU_OFF): arm OSI + RPMh sleep TCS.
extern "C" void tb710fu_lpm_enter_masked(void) {
    const int depth = __atomic_load_n(&gSleepDepth, __ATOMIC_ACQUIRE);
    gLastOsiRc = 0;
    gLastVotesRc = 0;
    gVotesActive = 0u;
    readSocModes(gBefore);
    if (depth >= 2) {
        gLastOsiRc = armcpu_sleep_set_osi(1u);
    }
    if (depth >= 3 && gRpmhReady) {
        const int mode = __atomic_load_n(&gSleepRpmhMode, __ATOMIC_ACQUIRE);
        if (mode >= 1) {
            const SleepVoteTable &tbl = (mode >= 2) ? gFullTable : gBusTable;
            const int rc = tcsSetsWrite(tbl);
            gLastVotesRc = rc;
            if (rc > 0) gVotesActive = 1u;
        }
    }
}

// Masked boot-core context right after wake (inline or reset-vector sleepDeepFinish).
extern "C" void tb710fu_lpm_exit_masked(void) {
    if (gVotesActive) {
        tcsSetsOff();
        gVotesActive = 0u;
    }
    readSocModes(gAfter);
    gHaveDelta = true;
}
