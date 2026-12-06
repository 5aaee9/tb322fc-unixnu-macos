// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC WCN7861 ("Peach" v2, SoC 0x40210200) peripheral & TME-L UART handshake (0x31/0x34).
//
// Wire protocol matches TB322FC Linux patch 0005-Bluetooth-qca-initialize-WCN7861-peripheral-and-TME-.patch:
//   1. IBS Wake (0xFD -> wait for 0xFC)
//   2. Peripheral version (31 00 f0 ff 02 05 00) -> verify product 0x21, rom 0x200, soc 0x40210200
//   3. Peripheral baud (31 00 f1 ff 02 02 <code(operBaud)>) + switch host UART to operBaud (3.2 Mbps)
//   4. Peripheral arbitrate (31 00 f0 ff 03 08 00 00) -> 0x17 already patched (e.g. Wi-Fi up), else
//      download brhperifw20.tlv + brhperinv20.bin + reset (31 00 f1 ff 01 03) + wait notify (03 00 00)
//   5. IBS Wake -> TME-L arbitrate (31 00 f0 ff 03 08 03 00) -> if 0, query TME version + download
//      tmel_peach_20.elf + wait notify (03 00 03)
//   6. Activate BT subsystem (31 00 f1 ff 03 00 01 01) -> 0x17 already active, else wait notify (02 01 01)
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace pianobt {

struct Wcn7861PeriState {
    uint8_t buf[1024] = {};
    size_t consumed = 0;
    bool notifyMatched = false;
    uint8_t notifyWant[3] = {};
    bool notifyArmed = false;
};

inline void wcn7861Compact(Port &p, Wcn7861PeriState &st)
{
    if (st.consumed > 0) {
        if (st.consumed < p.rawHave) {
            memmove(st.buf, st.buf + st.consumed, p.rawHave - st.consumed);
            p.rawHave -= st.consumed;
        } else {
            p.rawHave = 0;
        }
        st.consumed = 0;
    }
}

inline int wcn7861Wake(Port &p, Wcn7861PeriState &st)
{
    const Hw &hw = *p.hw;
    p.rawHave = 0;
    st.consumed = 0;
    const uint8_t wake = kIbsWakeInd;
    if (portSend(p, &wake, 1u, 500u)) {
        return -1;
    }
    const uint64_t deadline = hw.nowUs(hw.ctx) + 250000ull;
    while (hw.nowUs(hw.ctx) < deadline) {
        if (cancelled(hw)) return kBtCancelled;
        (void)portPoll(p);
        while (st.consumed < p.rawHave) {
            const uint8_t b = st.buf[st.consumed++];
            if (b == kIbsWakeAck) {
                wcn7861Compact(p, st);
                return 0;
            }
        }
        wcn7861Compact(p, st);
        hw.udelay(hw.ctx, 50);
    }
    return -2;
}

// Parse one 0x34 peripheral event packet from st.buf[st.consumed..p.rawHave].
// Returns: 1 = got packet (outLen bytes in out[0..outLen-1] starting AFTER 0x34), 0 = need more bytes.
inline int wcn7861NextPeriEvent(Port &p, Wcn7861PeriState &st, uint8_t *out, size_t cap, size_t *outLen)
{
    while (st.consumed < p.rawHave) {
        const uint8_t b = st.buf[st.consumed];
        if (b == 0x34u) {
            const size_t avail = p.rawHave - st.consumed;
            if (avail < 4u) {
                return 0;  // wait for header: type(0x34), host_id(0), ev(0xff), len
            }
            const size_t plen = st.buf[st.consumed + 3u];
            const size_t total = 4u + plen;
            if (avail < total) {
                return 0;
            }
            const size_t body = 3u + plen;  // bytes after 0x34
            if (body <= cap) {
                memcpy(out, st.buf + st.consumed + 1u, body);
                *outLen = body;
            } else {
                *outLen = 0;
            }
            st.consumed += total;
            wcn7861Compact(p, st);
            return *outLen ? 1 : 0;
        }
        // Skip IBS or stray single bytes cleanly.
        ++st.consumed;
    }
    wcn7861Compact(p, st);
    return 0;
}

inline void wcn7861CheckNotify(Wcn7861PeriState &st, const uint8_t *data, size_t len)
{
    if (!st.notifyArmed || len < 7u) return;
    if (data[0] == 0u && data[1] == 0xffu && data[3] == 0xf0u &&
        data[4] == st.notifyWant[0] && data[5] == st.notifyWant[1] && data[6] == st.notifyWant[2]) {
        st.notifyMatched = true;
    }
}

inline int wcn7861WaitNotify(Port &p, Wcn7861PeriState &st, unsigned timeoutMs)
{
    const Hw &hw = *p.hw;
    const uint64_t deadline = hw.nowUs(hw.ctx) + uint64_t(timeoutMs) * 1000ull;
    uint8_t ev[264];
    while (!st.notifyMatched && hw.nowUs(hw.ctx) < deadline) {
        if (cancelled(hw)) return kBtCancelled;
        (void)portPoll(p);
        size_t evLen = 0;
        while (wcn7861NextPeriEvent(p, st, ev, sizeof(ev), &evLen)) {
            wcn7861CheckNotify(st, ev, evLen);
            if (st.notifyMatched) break;
        }
        if (!st.notifyMatched) hw.udelay(hw.ctx, 100);
    }
    st.notifyArmed = false;
    return st.notifyMatched ? 0 : -110;
}

// Send a peripheral command frame (starts with 0x31) and optionally switch host baud and wait for reply.
// Returns >= 0 peripheral status byte, or < 0 on transport/timeout error.
inline int wcn7861PeriRequest(Port &p, Wcn7861PeriState &st, const uint8_t *cmd, size_t len,
                              uint32_t newSpeed, bool wait, bool *supportedOut = nullptr)
{
    const Hw &hw = *p.hw;
    if (len < 6u) return -22;
    const uint16_t opcode = uint16_t(uint16_t(cmd[2]) | (uint16_t(cmd[3]) << 8));
    const uint8_t subop = cmd[5];
    const uint8_t ssid = len > 6u ? cmd[6] : 0u;

    if (newSpeed) {
        if (portSetFlow(p, false)) return -5;
    }
    if (portSend(p, cmd, len, 2000u)) {
        if (newSpeed) (void)portSetFlow(p, true);
        return -5;
    }
    if (newSpeed) {
        if (portDrain(p, 200u)) {
            (void)portSetFlow(p, true);
            return -5;
        }
        hw.msleep(hw.ctx, 20u);
        const int brc = portSetBaud(p, newSpeed);
        (void)portSetFlow(p, true);
        if (brc) return -5;
    }
    if (!wait) {
        return 0;
    }

    const uint64_t deadline = hw.nowUs(hw.ctx) + 3000000ull;
    uint8_t ev[264];
    while (hw.nowUs(hw.ctx) < deadline) {
        if (cancelled(hw)) return kBtCancelled;
        (void)portPoll(p);
        size_t evLen = 0;
        while (wcn7861NextPeriEvent(p, st, ev, sizeof(ev), &evLen)) {
            wcn7861CheckNotify(st, ev, evLen);
            if (evLen < 7u || ev[0] != 0u || ev[1] != 0xffu || ev[3] != 0xf0u) {
                continue;
            }
            // Activate uses command status (ev[4] == 0), followed by async notify.
            if (opcode == 0xfff1u && subop == 0u && evLen >= 9u && ev[4] == 0u &&
                (uint16_t(ev[7]) | (uint16_t(ev[8]) << 8)) == 0xfff1u) {
                return int(ev[5]);
            }
            if (evLen < 10u || ev[4] != 1u ||
                (uint16_t(ev[6]) | (uint16_t(ev[7]) << 8)) != opcode ||
                ev[9] != subop) {
                continue;
            }
            if (opcode == 0xfff0u) {
                if (evLen < 11u || ev[10] != ssid) {
                    continue;
                }
                if (subop == 5u && supportedOut) {
                    const uint32_t prod = le32(ev + 11u);
                    const uint16_t rom = le16(ev + 17u);
                    const uint32_t soc = le32(ev + 19u);
                    *supportedOut = (ev[8] == 0u && evLen >= 24u &&
                                     prod == 0x21u && rom == 0x200u && soc == 0x40210200u);
                }
            }
            return int(ev[8]);
        }
        hw.udelay(hw.ctx, 50);
    }
    return -110;
}

inline int wcn7861PeriDownload(Port &p, Wcn7861PeriState &st, const FwIo &fw,
                               const char *name, uint8_t ssid, bool nvm, uint8_t baudCodeVal)
{
    uint32_t bytes = 0;
    if (!fw.size || !fw.read || fw.size(fw.ctx, name, &bytes) || bytes < 24u || bytes > 65536u) {
        return -2;
    }
    uint8_t cmd[243u + 8u] = {0x31u, 0x00u, 0xf0u, 0xffu, 0x00u, 0x06u, ssid, 0x00u};
    uint8_t *periBuf = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!periBuf) {
        return -12;
    }
    if (fw.read(fw.ctx, name, 0u, periBuf, bytes)) {
        IOFreeData(periBuf, bytes);
        return -5;
    }
    if (nvm) {
        for (size_t off = 4u; off + 12u <= bytes;) {
            const uint16_t tag = le16(periBuf + off);
            const uint16_t tlen = le16(periBuf + off + 2u);
            if (tlen > bytes - off - 12u) break;
            if (tag == 17u && tlen >= 2u) {
                periBuf[off + 13u] = baudCodeVal;
            }
            if (tag == 27u && tlen >= 2u) {
                periBuf[off + 13u] |= 1u;
            }
            off += 12u + tlen;
        }
    }
    int dlRc = 0;
    for (size_t off = 0u; off < bytes;) {
        const size_t chunk = (bytes - off > 243u) ? 243u : (bytes - off);
        cmd[4] = uint8_t(chunk + 3u);
        cmd[7] = uint8_t(chunk);
        memcpy(cmd + 8u, periBuf + off, chunk);
        const bool wait = nvm || (off + chunk == bytes);
        const int rc = wcn7861PeriRequest(p, st, cmd, chunk + 8u, 0u, wait);
        if (rc) {
            dlRc = rc < 0 ? rc : -5;
            break;
        }
        off += chunk;
    }
    IOFreeData(periBuf, bytes);
    return dlRc;
}

// Runs the WCN7861 peripheral handshake before standard QCA HCI setup.
// Returns 0 on success (sets baudAlreadySet=true when UART is already switched to operBaud),
// or 1 if peripheral wake did not answer (non-WCN7861 fallback), or < 0 on hard error.
inline int tb322fcWcn7861PeriSetup(Port &p, const FwIo &fw, uint32_t operBaud, bool &baudAlreadySet)
{
    baudAlreadySet = false;
    const int code = baudCode(operBaud ? operBaud : 3200000u);
    if (code < 0 || code > kBaudCodeMax) return -22;

    Wcn7861PeriState st;
    uint8_t *prevRaw = p.raw;
    const size_t prevCap = p.rawCap;
    const size_t prevHave = p.rawHave;
    p.raw = st.buf;
    p.rawCap = sizeof(st.buf);
    p.rawHave = 0;

    auto restorePort = [&]() {
        p.raw = prevRaw;
        p.rawCap = prevCap;
        p.rawHave = prevHave;
        p.evHead = p.evCount = 0;
        p.dec.reset();
    };

    const uint8_t cmdVer[7] = {0x31, 0x00, 0xf0, 0xff, 0x02, 0x05, 0x00};
    const uint8_t cmdBaud[7] = {0x31, 0x00, 0xf1, 0xff, 0x02, 0x02, uint8_t(code)};
    const uint8_t cmdArb[8] = {0x31, 0x00, 0xf0, 0xff, 0x03, 0x08, 0x00, 0x00};
    const uint8_t cmdReset[6] = {0x31, 0x00, 0xf1, 0xff, 0x01, 0x03};
    const uint8_t cmdTme[8] = {0x31, 0x00, 0xf0, 0xff, 0x03, 0x08, 0x03, 0x00};
    const uint8_t cmdTmeVer[7] = {0x31, 0x00, 0xf0, 0xff, 0x02, 0x05, 0x03};
    const uint8_t cmdAct[8] = {0x31, 0x00, 0xf1, 0xff, 0x03, 0x00, 0x01, 0x01};

    if (wcn7861Wake(p, st)) {
        restorePort();
        return 1;  // No peripheral wake ack -> let standard flow proceed
    }

    bool supported = false;
    int rc = wcn7861PeriRequest(p, st, cmdVer, sizeof(cmdVer), 0u, true, &supported);
    if (rc || !supported) {
        restorePort();
        return rc ? -10 : -19;
    }

    // Switch peripheral + host UART to operBaud (3.2 Mbps). Expect status == 1.
    rc = wcn7861PeriRequest(p, st, cmdBaud, sizeof(cmdBaud), operBaud, true);
    if (rc != 1) {
        restorePort();
        return -11;
    }
    baudAlreadySet = true;

    // Arbitrate peripheral patch (0x17 = already patched by Wi-Fi / prior boot).
    rc = wcn7861PeriRequest(p, st, cmdArb, sizeof(cmdArb), 0u, true);
    if (rc == 0) {
        rc = wcn7861PeriDownload(p, st, fw, "brhperifw20.tlv", 0u, false, uint8_t(code));
        if (!rc) rc = wcn7861PeriDownload(p, st, fw, "brhperinv20.bin", 0u, true, uint8_t(code));
        if (rc) {
            restorePort();
            return -12;
        }
        st.notifyWant[0] = 3; st.notifyWant[1] = 0; st.notifyWant[2] = 0;
        st.notifyMatched = false; st.notifyArmed = true;
        rc = wcn7861PeriRequest(p, st, cmdReset, sizeof(cmdReset), 0u, true);
        if (rc || wcn7861WaitNotify(p, st, 3000u)) {
            restorePort();
            return -13;
        }
    } else if (rc != 0x17) {
        restorePort();
        return -14;
    }

    // Wake and check TME-L (subsystem 3).
    if (wcn7861Wake(p, st)) {
        restorePort();
        return -15;
    }
    rc = wcn7861PeriRequest(p, st, cmdTme, sizeof(cmdTme), 0u, true);
    if (rc == 0 || rc == 0x17) {
        const bool tmePatched = (rc == 0x17);
        bool tmeOk = false;
        rc = wcn7861PeriRequest(p, st, cmdTmeVer, sizeof(cmdTmeVer), 0u, true, &tmeOk);
        if (rc || !tmeOk) {
            restorePort();
            return -16;
        }
        if (!tmePatched) {
            st.notifyWant[0] = 3; st.notifyWant[1] = 0; st.notifyWant[2] = 3;
            st.notifyMatched = false; st.notifyArmed = true;
            rc = wcn7861PeriDownload(p, st, fw, "tmel_peach_20.elf", 3u, false, uint8_t(code));
            if (rc || wcn7861WaitNotify(p, st, 3000u)) {
                restorePort();
                return -17;
            }
        }
    } else if (rc != 5 && rc != 6) {
        restorePort();
        return -18;
    }

    // Activate Bluetooth subsystem (subsystem 1).
    st.notifyWant[0] = 2; st.notifyWant[1] = 1; st.notifyWant[2] = 1;
    st.notifyMatched = false; st.notifyArmed = true;
    rc = wcn7861PeriRequest(p, st, cmdAct, sizeof(cmdAct), 0u, true);
    if (rc == 0x17) {
        st.notifyArmed = false;
        rc = 0;
    } else if (rc == 0) {
        rc = wcn7861WaitNotify(p, st, 3000u);
    } else {
        st.notifyArmed = false;
        rc = -20;
    }

    restorePort();
    return rc;
}

}  // namespace pianobt
