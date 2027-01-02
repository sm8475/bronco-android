#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Build the sound topology with speaker protection, recording levels and phone calls.

The tuning is Motorola's. It is read from the stock calibration file
(MTP_acdb_cal.acdb), so never publish the output.

Usage: build.py TOPOLOGY-REPO ACDB VOICE-RX VOICE-TX OUT.bin
TOPOLOGY-REPO is github.com/Srinivas-Kandagatla/audioreach-topology, branch
glymur, which has the graphs for speaker protection. VOICE-RX and VOICE-TX are
folders that acdb-graph wrote.
"""
import os, re, shutil, struct, subprocess, sys, tempfile

import voice

SP, VI = 0x4586, 0x458A                 # module instances in the stock graph
SP_KEY, VI_KEY = 0xBE000000, 0xBF000000 # SPK_PRO_DEV_MAP, SPK_PRO_VI_MAP
MODULES = {'2spkr': ('sp', 0x0700109D, SP, SP_KEY),
           'vi_2spkr': ('sp_vi', 0x0700109E, VI, VI_KEY)}
# Sent by the driver on each start: operation mode, R0/T0, channel map.
# Results that can only be read: 0x080011F9, 0x080011FB, 0x080011FE, 0x08001200.
RUNTIME = {0x080011E9, 0x080011F4, 0x080011F5, 0x08001203,
           0x080011F9, 0x080011FB, 0x080011FE, 0x08001200}
RATE = 48000

# Stock's chain for recordings at a distance: a filter against rumble, a gain
# and a compressor
MIC_FILTER, MIC_GAIN, MIC_LEVEL = 0x4331, 0x4329, 0x432A


class Acdb:
    """Calibration records of an ACDB file, layout as in the open libar-acdb"""
    def __init__(self, path):
        self.d = open(path, 'rb').read()
        self.chunk = {}
        o = self.d.index(b'HEAD')
        while o + 8 <= len(self.d):
            self.chunk[self.d[o:o + 4].decode('latin1')] = o + 8
            o += 8 + self.u(o + 4)

    def u(self, o):
        return struct.unpack_from('<I', self.d, o)[0]

    def records(self, iid):
        """{((key, value), ...): {param id: data}}"""
        c, u, found = self.chunk, self.u, {}
        o = c['CSLU']
        count = u(o)
        o += 4
        for _ in range(count):
            tables = u(o + 4)
            o += 8
            for _ in range(tables):
                k, l = c['CAKT'] + u(o), c['CDLU'] + u(o + 4)
                o += 8
                keys = [u(k + 4 + 4 * i) for i in range(u(k))]
                nkeys, entries = u(l), u(l + 4)
                l += 8
                for _ in range(entries):
                    kv = tuple(zip(keys, (u(l + 4 * i) for i in range(nkeys))))
                    l += 4 * nkeys
                    p, q = c['CDDE'] + u(l), c.get('CDDO', c.get('CDD0')) + u(l + 4)
                    l += 12
                    for i in range(u(p)):
                        if u(p + 4 + 8 * i) == iid:
                            a = c['POOL'] + u(q + 4 + 4 * i)
                            found.setdefault(kv, {})[u(p + 8 + 8 * i)] = \
                                self.d[a + 4:a + 4 + u(a)]
        return found


def module_file(name, mid, params, macro):
    """m4 source of one module with its tuning, records padded to 8 bytes"""
    iid = '0x`\'IID_HEX'
    words = []
    for pid, data in sorted(params.items()):
        words += [iid, f'{pid:#010x}', f'{len(data):#010x}', '0x00000000']
        data += bytes(-len(data) % 8)
        words += [f'{w:#010x}' for (w,) in struct.iter_unpack('<I', data)]
    words = [f'{4 * len(words):#010x}', '0x01001006', '0x00000000', '0x00000000'] + words
    blob = ",'\n".join('`               ' + ','.join(words[i:i + 4])
                       for i in range(0, len(words), 4))
    blob = blob.replace('`               ', "`        words \"", 1) + "\"'"
    ports = '\n'.join(f'`                {t} STR(${n})\'' for t, n in (
        ('AR_TKN_U32_MODULE_MAX_IP_PORTS', 5), ('AR_TKN_U32_MODULE_MAX_OP_PORTS', 6),
        ('AR_TKN_U32_MODULE_IN_PORTS', 7), ('AR_TKN_U32_MODULE_OUT_PORTS', 8),
        ('AR_TKN_U32_MODULE_SRC_OP_PORT_ID', 9), ('AR_TKN_U32_MODULE_DST_IN_PORT_ID', 10),
        ('AR_TKN_U32_MODULE_SRC_INSTANCE_ID', 4), ('AR_TKN_U32_MODULE_DST_INSTANCE_ID', 11)))
    return f"""include(`util/util.m4') dnl
define(`{macro}',
`'dnl
`pushdef(`IID_HEX', `'eval($4,16,8))'dnl
`'
`SectionVendorTuples."NAME_PREFIX.{name}$1_tuples" {{'
`        tokens "audioreach_tokens"'
`'
`        tuples."word.u32_data" {{'
`                AR_TKN_U32_MODULE_INSTANCE_ID STR($4)'
`                AR_TKN_U32_MODULE_ID STR({mid:#010x})'
{ports}
`        }}'
`}}'
`'
`SectionData."NAME_PREFIX.{name}$1_data" {{'
`        tuples "NAME_PREFIX.{name}$1_tuples"'
`}}'
`'
`SectionData."NAME_PREFIX.{name}$1_cfg_data" {{'
{blob}
`}}'
`'
`SectionWidget."NAME_PREFIX.{name}$1" {{'
`        index STR($1)'
`        type "src"'
`        no_pm "true"'
`        subseq "10"'
`        data ['
`                "NAME_PREFIX.sub_graph$2_data"'
`                "NAME_PREFIX.container$3_data"'
`                "NAME_PREFIX.{name}$1_data"'
`                "NAME_PREFIX.{name}$1_cfg_data"'
`        ]'
`}}'dnl
`popdef(`IID_HEX')') dnl
"""


def tuning(acdb, iid, key):
    """The tuning for protection switched on; all such variants must agree"""
    on = [p for kv, p in acdb.records(iid).items()
          if kv and all(k == key and v for k, v in kv)]
    assert on and all(p == on[0] for p in on), f'{iid:#x}: unclear tuning'
    params = {k: v for k, v in on[0].items() if k not in RUNTIME}
    assert struct.unpack('<I', params[0x08001026])[0] == 1, 'module is not enabled'
    return params


def recording_levels(acdb, tmp):
    """Put stock's filter and compressor into the graph of recordings"""
    def params(iid):
        p, = acdb.records(iid).values()
        return dict(p)

    level = params(MIC_FILTER)
    gain, = struct.unpack('<I', params(MIC_GAIN)[0x08001006])
    # The filter applies the gain as well: one configuration for both channels, Q27
    *head, pregain = struct.unpack('<4I', level[0x08001021])
    assert head == [1, 6, 0], 'filter channels'
    level[0x08001021] = struct.pack('<4I', *head, pregain * gain >> 13)
    path = f'{tmp}/audioreach/subgraph-stream-capture.m4'
    text = open(path).read()
    for old, new in (
            ("include(`audioreach/module_log.m4') dnl\n",
             "include(`audioreach/module_log.m4') dnl\n"
             "include(`audioreach/module_mic_filter.m4') dnl\n"
             "include(`audioreach/module_mic_level.m4') dnl\n"),
            # As in the stock graph, for the added modules
            ("define(`CONT_STACK_SIZE', 8192)", "define(`CONT_STACK_SIZE', 16384)"),
            ("define(`SG_INDEX', 1) dnl\n",
             "define(`MIC_FILTER_IID', eval(MOD_IID_START + 5)) dnl\n"
             "define(`MIC_LEVEL_IID', eval(MOD_IID_START + 6)) dnl\n"
             "define(`SG_INDEX', 1) dnl\n"),
            ("""`                "NAME_PREFIX.pcm_converter$1, , NAME_PREFIX.mfc$1"'\n""",
             """`                "NAME_PREFIX.mic_filter$1, , NAME_PREFIX.mfc$1"'\n"""
             """`                "NAME_PREFIX.mic_level$1, , NAME_PREFIX.mic_filter$1"'\n"""
             """`                "NAME_PREFIX.pcm_converter$1, , NAME_PREFIX.mic_level$1"'\n"""),
            ("MFC_MODULE_IID, 1, 1, 1, 2, PCMCNV_MODULE_IID)\n",
             "MFC_MODULE_IID, 1, 1, 1, 2, MIC_FILTER_IID)\n"
             "AR_MODULE_MIC_FILTER(MOD_INDEX, SG_INDEX, CONTAINER_INDEX, MIC_FILTER_IID, "
             "1, 1, 1, 1, 1, 2, MIC_LEVEL_IID)\n"
             "AR_MODULE_MIC_LEVEL(MOD_INDEX, SG_INDEX, CONTAINER_INDEX, MIC_LEVEL_IID, "
             "1, 1, 1, 1, 1, 2, PCMCNV_MODULE_IID)\n")):
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    open(path, 'w').write(text)
    for name, mid, p in (('mic_filter', 0x07001014, level),
                         ('mic_level', 0x07001017, params(MIC_LEVEL))):
        with open(f'{tmp}/audioreach/module_{name}.m4', 'w') as m:
            m.write(module_file(name, mid, p, f'AR_MODULE_{name.upper()}'))


def speaker_mixer(tmp):
    """Put a mixer in front of the speakers, as in the stock graph: each stream
    and the phone call get an input of their own"""
    path = f'{tmp}/audioreach/subgraph-device-codec-sp-dma-playback-2spkr.m4'
    text = open(path).read()
    for old, new in (
            ("include(`audioreach/module_mfc.m4') dnl\n",
             "include(`audioreach/module_mfc.m4') dnl\n"
             "include(`audioreach/module_sal.m4') dnl\n"),
            ("define(`SG_INDEX', 1) dnl\n",
             "define(`SAL_MODULE_IID', eval(MOD_IID_START + 5)) dnl\n"
             "define(`SG_INDEX', 1) dnl\n"),
            ("""`                "NAME_PREFIX.mfc$1, , $2 Audio Mixer"'\n""",
             """`                "NAME_PREFIX.sal$1, , $2 Audio Mixer"'\n"""
             """`                "NAME_PREFIX.mfc$1, , NAME_PREFIX.sal$1"'\n"""),
            ("AR_MODULE_MFC(MOD_INDEX,",
             "AR_MODULE_SAL(MOD_INDEX, SG_INDEX, CONTAINER_INDEX, SAL_MODULE_IID, "
             "9, 1, 1, 2, MFC_MODULE_IID)\nAR_MODULE_MFC(MOD_INDEX,")):
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    open(path, 'w').write(text)
    mfc = open(f'{tmp}/audioreach/module_mfc.m4').read()
    with open(f'{tmp}/audioreach/module_sal.m4', 'w') as m:
        m.write(mfc.replace('AR_MODULE_MFC', 'AR_MODULE_SAL').replace('.mfc$1', '.sal$1')
                .replace('STR(MODULE_ID_MFC)', 'STR(0x07001010)'))


def main(repo, acdb, voice_rx, voice_tx, out):
    here = os.path.dirname(os.path.abspath(__file__))
    acdb = Acdb(acdb)
    with tempfile.TemporaryDirectory() as tmp:
        for d in ('audioreach', 'util'):
            shutil.copytree(os.path.join(repo, d), os.path.join(tmp, d))
        for suffix, (name, mid, iid, key) in MODULES.items():
            params = tuning(acdb, iid, key)
            static = params[0x080011E8 if iid == SP else 0x080011F6]
            f = struct.unpack_from('<3I', static)
            assert (f[0], f[2]) == (RATE, 2) if iid == SP else f[:2] == (2, RATE), 'format'
            with open(f'{tmp}/audioreach/module_speaker_protection_{suffix}.m4', 'w') as m:
                m.write(module_file(name, mid, params, f'AR_MODULE_{name.upper()}_2SPKR'))
        recording_levels(acdb, tmp)
        speaker_mixer(tmp)
        # The driver sets the feedback format itself and does not know the
        # topology's tokens for it
        path = f'{tmp}/audioreach/subgraph-control-link.m4'
        text, n = re.subn(r"^`ifelse\(`\$7'.*?STR\(\$9\)'\)'\n", '', open(path).read(),
                          flags=re.S | re.M)
        assert n == 1
        open(path, 'w').write(text)
        conf = os.path.join(tmp, 'out.conf')
        with open(conf, 'w') as c:
            subprocess.run(['m4', '-I', tmp, os.path.join(here, 'motorola-bronco.m4')],
                           check=True, stdout=c)
        # The speakers also play the calls
        text, n = re.subn(r'(SectionWidget."WSA_CODEC_DMA_RX_0 Audio Mixer".*?\n)(\s*)MultiMedia1\n',
                          rf'\1\2MultiMedia1\n\2{voice.RX}\n', open(conf).read(), count=1, flags=re.S)
        assert n == 1
        open(conf, 'w').write(text + voice.generate(voice.Voice(voice_rx, voice_tx, voice.VSID)))
        subprocess.run(['alsatplg', '-c', conf, '-o', out], check=True)


if __name__ == '__main__':
    if len(sys.argv) != 6:
        sys.exit(__doc__)
    main(*sys.argv[1:])
