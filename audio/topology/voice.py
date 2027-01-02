#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Voice call graphs for the sound topology.

A call runs inside the audio DSP, between the modem and the codecs. The graphs
and their tuning are Motorola's, read from the stock calibration file by
acdb-graph, so never publish the output.

Usage: voice.py [--loopback] [--no-echo-cancel] RX-DIR TX-DIR > voice.conf
--loopback plays the microphone back after a second, without the modem.
"""
import struct, sys

RX, TX = 'MultiMedia5', 'MultiMedia6'
FRONTEND = {RX: 4, TX: 5}
RX_SG = (0xB0000040, 0xB0000041, 0xB0000044, 0xB0000045)
TX_SG = (0xB000003E, 0xB000003F)
TONE = 0xE000015A                       # tones from the modem, not connected
FROM_MODEM, TO_MODEM = 0x41B1, 0x41B0
POP, SPLITTER, ECHO_IN, TX_STREAM_IN = 0x41DF, 0x416A, 0x4199, 0x47B8
RX_MFC = 0x41DD
# Endpoints of the stock device graphs and ours in motorola-bronco.m4
SPEAKER, MIC = {0x43B3: 0x6043}, {0x43AF: 0x6060}
# The renderer must run in the container of the speaker endpoint, whose
# interrupts drive it
CONTAINER = {0xE0000036: 0x4005}
SPEAKER_CONTAINER = {0x08001011: (1, 3), 0x08001013: (8192,), 0x08001012: (1,),
                     0x08001014: (2,)}
APM, VCPM = 1, 4
VSID, VSID_LOOPBACK = 0x11C05000, 0x12006000
# Gain modules with a control: volume of the other side, own microphone
GAIN = {0x41D4: 'Voice Call Playback Volume', 0x455E: 'Voice Call Capture Volume'}
VOLUME = 0                              # 3 dB steps, 0 is the loudest, 7 the quietest
OPEN, DEVICE_LINKS, SET, CALIBRATION, SET_LATE = range(1, 6)
TOKENS = {'SG': 2, 'DAI': 1, 'PERF': 3, 'DIR': 4, 'SCENARIO': 5, 'VSID': 6,
          'CONT': 100, 'CAP': 101, 'STACK': 102, 'POS': 103, 'DOMAIN': 104,
          'MOD': 200, 'IID': 201, 'IN_PORTS': 202, 'OUT_PORTS': 203, 'SRC': 208,
          'SRC_PORT0': 206, 'DST_PORT0': 207, 'DST0': 209}
for n in range(1, 8):
    TOKENS.update({f'SRC_PORT{n}': 207 + 3 * n, f'DST_PORT{n}': 208 + 3 * n,
                   f'DST{n}': 209 + 3 * n})


def params(blob):
    o = 0
    while o + 16 <= len(blob):
        iid, pid, size, _ = struct.unpack_from('<4I', blob, o)
        yield iid, pid, blob[o + 16:o + 16 + size]
        o += 16 + (size + 7 & ~7)


def param(iid, pid, data):
    return struct.pack('<4I', iid, pid, len(data), 0) + data + bytes(-len(data) % 8)


def words(*w):
    return struct.pack(f'<{len(w)}I', *w)


def props(d, o, n):
    out = {}
    for _ in range(n):
        pid, size = struct.unpack_from('<2I', d, o)
        out[pid] = struct.unpack_from(f'<{size // 4}I', d, o + 8)
        o += 8 + size
    return o, out


class Voice:
    def __init__(self, rx_dir, tx_dir, vsid, echo_cancel=True):
        tx_sg = TX_SG if echo_cancel else TX_SG[1:]
        self.tx_in = ECHO_IN if echo_cancel else TX_STREAM_IN
        self.sg, self.cont, self.mod = {}, {}, {}
        self.conn, self.link = set(), {}
        self.open = {RX: b'', TX: b''}
        self.cal = {RX: b'', TX: b''}
        self.set = {RX: b'', TX: b''}
        self.vsid = vsid
        for fe, path, sgs in ((RX, rx_dir, RX_SG), (TX, tx_dir, tx_sg)):
            for sg in sgs:
                self.load(fe, open(f'{path}/sg_{sg:08x}.spf', 'rb').read())
                self.load_cal(fe, f'{path}/cal_{sg:08x}')
            self.load(fe, open(f'{path}/conn.spf', 'rb').read())
        self.mod = {i: m for i, m in self.mod.items() if m['cont'] != TONE}
        # As in the stock speaker graph: the echo canceller hears what is played
        self.mod[SPLITTER] = dict(self.mod[POP], id=0x07001011, ports=(1, 2))
        self.conn = {c for c in self.conn if c[0] != SPLITTER}
        self.conn |= {(POP, 1, SPLITTER, 2), (SPLITTER, 3, ECHO_IN, 4)}
        self.conn = {c for c in self.conn if c[0] in self.mod and c[2] in self.mod}
        self.set = {fe: b''.join(param(*p) for p in params(d) if p[0] in self.mod)
                    for fe, d in self.set.items()}

    def load_cal(self, fe, path):
        try:
            d = open(path + '.p', 'rb').read()
            self.cal[fe] += b''.join(param(*p) for p in
                                     params(d[8:8 + struct.unpack_from('<I', d, 4)[0]]))
        except FileNotFoundError:
            pass
        try:
            self.set[fe] += open(path + '.np', 'rb').read()
        except FileNotFoundError:
            pass

    def load(self, fe, blob):
        for iid, pid, d in params(blob):
            if iid != APM:
                self.open[fe] += param(iid, pid, d)
                continue
            n, o = struct.unpack_from('<I', d)[0], 4
            for _ in range(n):
                a = struct.unpack_from('<5I', d.ljust(o + 20, b'\0'), o)
                if pid == 0x08001001:
                    o, p = props(d, o + 8, a[1])
                    self.sg[a[0]] = dict(p, fe=fe)
                elif pid == 0x08001000:
                    o, p = props(d, o + 8, a[1])
                    self.cont[a[0]] = p
                elif pid == 0x08001002:
                    for i in range(a[2]):
                        mid, m = struct.unpack_from('<2I', d, o + 12 + 8 * i)
                        self.mod[m] = {'id': mid, 'sg': a[0], 'cont': a[1], 'ports': (1, 1)}
                    o += 12 + 8 * a[2]
                elif pid == 0x08001003:
                    o, p = props(d, o + 8, a[1])
                    if a[0] in self.mod and 0x08001015 in p:
                        self.mod[a[0]]['ports'] = p[0x08001015]
                elif pid == 0x08001004:
                    self.conn.add(a[:4])
                    o += 16
                elif pid == 0x08001061:
                    end = props(d, o + 20, a[4])[0]
                    self.link.setdefault(frozenset((a[:2], a[2:4])), (a[0], a[2], d[o:end]))
                    o = end

    def fe(self, iid):
        return self.sg[self.mod[iid]['sg']]['fe']

    def links(self):
        """Control links by graph; TX opens first, so RX has the common ones"""
        out = {RX: [], TX: [], None: []}
        ends = {**SPEAKER, **MIC}
        for a, b, d in self.link.values():
            if not all(i in self.mod or i in ends for i in (a, b)):
                continue
            d = bytearray(d)
            struct.pack_into('<I', d, 0, ends.get(a, a))
            struct.pack_into('<I', d, 8, ends.get(b, b))
            fes = {self.fe(i) for i in (a, b) if i in self.mod}
            fe = None if {a, b} & set(SPEAKER) else TX if fes == {TX} else RX
            out[fe].append(bytes(d))
        return out

    def config(self, fe):
        """What the driver sends, in the order and with the session of the HAL"""
        link = self.links()
        c = {OPEN: param(APM, 0x08001061, words(len(link[fe])) + b''.join(link[fe])) +
             self.open[fe], CALIBRATION: self.cal[fe]}
        if fe == TX:
            c[SET] = self.set[TX]
            return c
        c[DEVICE_LINKS] = b''.join(param(APM, 0x08001061, words(1) + d) for d in link[None])
        # The session, then its microphone channels. TX must be configured before RX:
        # the DSP uses only calibration that it has when the session starts.
        c[SET] = self.set[RX] + param(VCPM, 0x080011BC, words(self.vsid)) + \
            param(VCPM, 0x08001310, words(self.vsid, 1))
        if self.vsid == VSID_LOOPBACK:
            c[SET] += param(VCPM, 0x08001311, words(self.vsid, 1000))
        c[SET] += param(RX_MFC, 0x08001024, struct.pack('<IHH2H', 48000, 16, 2, 1, 2))
        # Volume step, no boost, no bandwidth extension
        c[SET_LATE] = param(VCPM, 0x0800116B, words(self.vsid, 3, 0x08001166, VOLUME,
                                                    0x080011B6, 0, 0x08001167, 0))
        return c


def tuples(name, values):
    body = '\n'.join(f'\t\t{k} "{v:#x}"' for k, v in values.items())
    return (f'SectionVendorTuples."{name}_tuples" {{\n\ttokens "voice_tokens"\n'
            f'\ttuples."word.u32_data" {{\n{body}\n\t}}\n}}\n'
            f'SectionData."{name}_data" {{\n\ttuples "{name}_tuples"\n}}\n')


def mixer_control(name, fe, sg):
    return (f'SectionControlMixer."{name}" {{\n\treg "-1"\n\tindex "{fe}"\n\tmax "1"\n'
            f'\tinvert "false"\n\tchannel."fl" {{\n\t\treg "-1"\n\t\tmax "1"\n\t}}\n'
            f'\tops."ctl" {{\n\t\tget "256"\n\t\tput "256"\n\t\tinfo "1"\n\t}}\n'
            f'\tdata [\n\t\t"{sg}"\n\t]\n}}\n')


def gain_control(name):
    return (f'SectionControlMixer."{name}" {{\n\tindex "0"\n\tmax "8192"\n\tinvert "false"\n' +
            ''.join(f'\tchannel."{c}" {{\n\t\treg "0"\n\t\tshift "0"\n\t}}\n' for c in ('FL', 'FR')) +
            '\tops."ctl" {\n\t\tget "257"\n\t\tput "257"\n\t\tinfo "1"\n\t}\n}\n')


def generate(v):
    out = ['SectionVendorTokens."voice_tokens" {\n' +
           '\n'.join(f'\t{k} "{n}"' for k, n in TOKENS.items()) + '\n}\n']
    groups = set()
    for iid, m in sorted(v.mod.items()):
        sg, cont = m['sg'], CONTAINER.get(m['cont'], m['cont'])
        fe, p = v.fe(iid), v.sg[sg]
        name = f'voice.{iid:04x}'
        if ('sg', sg) not in groups:
            t = {'SG': sg, 'DAI': FRONTEND[fe], 'PERF': p[0x0800100E][0],
                 'DIR': p[0x0800100F][0], 'SCENARIO': p[0x08001010][0]}
            if 0x080010CC in p:
                t['VSID'] = p[0x080010CC][0]
            out.append(tuples(f'voice.sg{sg:08x}', t))
        if ('cont', cont) not in groups:
            c = SPEAKER_CONTAINER if m['cont'] in CONTAINER else v.cont[m['cont']]
            out.append(tuples(f'voice.cont{cont:08x}', {
                'CONT': cont, 'CAP': c[0x08001011][1], 'STACK': c[0x08001013][0],
                'POS': c[0x08001012][0], 'DOMAIN': c[0x08001014][0]}))
        groups |= {('sg', sg), ('cont', cont)}
        t = {'IID': iid, 'MOD': m['id'], 'IN_PORTS': m['ports'][0],
             'OUT_PORTS': m['ports'][1], 'SRC': iid}
        conn = sorted(c for c in v.conn if c[0] == iid)
        assert len(conn) <= min(8, m['ports'][1]), f'{iid:#x}: {conn}'
        for n, (_, port, dst, dst_port) in enumerate(conn):
            t.update({f'SRC_PORT{n}': port, f'DST_PORT{n}': dst_port, f'DST{n}': dst})
        out.append(tuples(name, t))
        data = [f'voice.sg{sg:08x}', f'voice.cont{cont:08x}', name]
        if iid in (FROM_MODEM, TO_MODEM):
            for kind, blob in sorted(v.config(fe).items()):
                blob = words(len(blob), 0x01001006, kind, 0) + blob
                assert len(blob) <= 16384
                out.append(f'SectionData."{name}_cfg{kind}_data" {{\n\tbytes "' +
                           ','.join(f'{b:#04x}' for b in blob) + '"\n}\n')
                data.append(f'{name}_cfg{kind}')
        kind = {FROM_MODEM: f'aif_in"\n\tstream_name "{RX} Playback',
                TO_MODEM: f'aif_out"\n\tstream_name "{TX} Capture'}.get(iid, 'buffer')
        if iid in GAIN:
            out.append(gain_control(GAIN[iid]))
            kind = f'pga"\n\tmixer [\n\t\t"{GAIN[iid]}"\n\t]\n\tevent_type "1"\n\tevent_flags "15'
        out.append(f'SectionWidget."{name}" {{\n\tindex "{FRONTEND[fe]}"\n\ttype "{kind}"\n'
                   '\tno_pm "true"\n\tsubseq "10"\n\tdata [\n' +
                   '\n'.join(f'\t\t"{d}_data"' for d in data) + '\n\t]\n}\n')
    routes = {fe: [f'voice.{c[2]:04x}, , voice.{c[0]:04x}' for c in sorted(v.conn)
                   if v.fe(c[0]) == v.fe(c[2]) == fe] for fe in (RX, TX)}
    routes[RX].append(f'WSA_CODEC_DMA_RX_0 Audio Mixer, {RX}, voice.{SPLITTER:04x}')
    routes[TX] += [f'voice.{v.tx_in:04x}, , {TX} Mixer',
                   f'{TX} Mixer, TX_CODEC_DMA_TX_3, device120.logger1']
    sg = {fe: f"voice.sg{v.mod[i]['sg']:08x}_data" for fe, i in ((RX, SPLITTER), (TX, v.tx_in))}
    out.append(mixer_control(RX, FRONTEND[RX], sg[RX]))
    out.append(f'SectionWidget."{TX} Mixer" {{\n\treg "-1"\n\tindex "{FRONTEND[TX]}"\n'
               f'\ttype "mixer"\n\tmixer [\n\t\t"TX_CODEC_DMA_TX_3"\n\t]\n'
               f'\tdata [\n\t\t"{sg[TX]}"\n\t]\n}}\n')
    for fe, way, channels in ((RX, 'Playback', 2), (TX, 'Capture', 2)):
        n = FRONTEND[fe]
        out.append(f'SectionGraph."{fe} voice" {{\n\tindex "{n}"\n\tlines [\n' +
                   '\n'.join(f'\t\t"{r}"' for r in routes[fe]) + '\n\t]\n}\n')
        out.append(f'SectionPCMCapabilities."{fe} {way}" {{\n\tformats "S16_LE"\n'
                   f'\trate_min "48000"\n\trate_max "48000"\n'
                   f'\tchannels_min "{channels}"\n\tchannels_max "{channels}"\n}}\n'
                   f'SectionPCM."{fe} {way}" {{\n\tindex "{n}"\n\tid "{n}"\n'
                   f'\tdai."{fe} {way}" {{\n\t\tid "{n}"\n\t}}\n'
                   f'\tpcm."{way.lower()}" {{\n\t\tcapabilities "{fe} {way}"\n\t}}\n}}\n')
    return '\n'.join(out)


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a[:2] != '--']
    if len(args) != 2:
        sys.exit(__doc__)
    sys.stdout.write(generate(Voice(*args, VSID_LOOPBACK if '--loopback' in sys.argv else VSID,
                                    '--no-echo-cancel' not in sys.argv)))
