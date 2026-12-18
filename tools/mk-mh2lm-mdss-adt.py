#!/usr/bin/env python3
"""Derive a display ADT; opt-in v1 resources add PHY/PLL and RPMh service."""
from pathlib import Path
import struct
import sys
import argparse
import adt

SOC_BASE = 0x01000000
LOW_ALIAS = 0x100000000
WINDOWS = ((0x0010b000, 0x1000), (0x0af00000, 0x3000),
           (0x0ae05000, 0x1000), (0x0ae02000, 0x1000),
           (0x0ae6b800, 0x800), (0x0ae6c000, 0x800),
           (0x0ae94000, 0x400), (0x15000000, 0x2000), (0x15082000, 0x1000))
IRQ_WINDOWS = ((0x0ae00000, 0x2000), (0x0ae6e800, 0x200), (0x17a00000, 0x10000))
PHY_WINDOW = (0x0ae94400, 0x760)  # includes PLL0 +0x500; one owner/map
RPMH_WINDOWS = ((0x18220000, 0x100), (0x18220d00, 0x3000), (0x0c3f000c, 8))
# The panel reset/TE pads are owned through TLMMGPIOController's AGPIO
# handles, so this node no longer carries their tile windows: the controller
# is the only mapper of TLMM.
# C2: the four GCC pages this port may need. The first page is also the
# first window of arm-io/mdss, which maps it read-only today: both nodes name
# the same physical page on purpose, and only the clock backend may ever own
# a write to it. Every entry is a resolved physical address: the SM8150 GCC
# block sits at 0x00100000 (sm8150.dtsi reg = <0x100000 0x1f0000>), so the
# vendor driver offsets 0x33008/0x43008/0x62000 live on the pages below, and
# the bare offsets are never ranges of their own.
GCC_WINDOWS = ((0x0010b000, 0x1000), (0x00133000, 0x1000),
               (0x00143000, 0x1000), (0x00162000, 0x1000))
# C2-06 appends one more range, the NPU block, and only when it asks for it. The
# four above are the ABI every GCC tree carries; the fifth is the voted page the
# probe reads, so a tree without the opt-in keeps a four-range reg list.
GCC_PROBE_WINDOW = ((0x0014d000, 0x1000),)
NOC_WINDOWS = ((0x0af20000, 0x1c00), (0x0af21c00, 0x3000), (0x0af30000, 0x3fd4))
# SM8150 TLMM: four 1 MiB tile windows (west, east, north, south). The pad
# slot inside a tile is 0x1000 * global pin number, so a full 1 MiB window
# covers every pad the 175-pad table can reach.
TLMM_WINDOWS = ((0x03100000, 0x100000), (0x03500000, 0x100000),
                (0x03900000, 0x100000), (0x03d00000, 0x100000))


def append_qupv3_0_nodes(arm, encode, gic_ph=0):
    # V0/A2: Shared audio/haptics QUPv3_0 bus (0x008c0000) + GCC wrap0 clock
    # (0x00117000 + vote0 0x00152000+0x0c) + SE4 I2C (0x00890000, 400 kHz,
    # gpio51/52 func=1, native GENI FIFO + GIC SPI 605 / INTID 637) with
    # children dw7800@59, cs35l41-l@40, cs35l41-r@41.
    if not any(n.name == 'qup0-clock' for n in arm.children):
        qclk0 = adt.Node()
        qclk0.props = [('name', 0, b'qup0-clock\0'),
                       ('compatible', 0, b'qcom,sm8150-qup0-clock\0'),
                       ('reg', 0, encode(((0x00117000, 0x1000),
                                          (0x00152000, 0x1000)))),
                       ('qcom,wrapper-id', 0, struct.pack('<I', 0)),
                       ('sweet,qup-clock-abi', 0, struct.pack('<I', 1))]
        arm.children.append(qclk0)
    if not any(n.name == 'qupv3-0' for n in arm.children):
        qup0 = adt.Node()
        qup0.props = [('name', 0, b'qupv3-0\0'),
                      ('compatible', 0, b'qcom,qupv3-geni-se\0'),
                      ('reg', 0, encode(((0x008c0000, 0x6000),))),
                      ('#address-cells', 0, struct.pack('<I', 2)),
                      ('#size-cells', 0, struct.pack('<I', 2)),
                      ('ranges', 0, b''),
                      ('qcom,wrapper-id', 0, struct.pack('<I', 0)),
                      ('sweet,qupv3-abi', 0, struct.pack('<I', 1))]
        if gic_ph:
            # GIC SPI 605 -> INTID 637 (LEVEL_HIGH = 4) for qupv3_se4_i2c
            qup0.props.extend([
                ('interrupt-parent', 0, struct.pack('<I', gic_ph)),
                ('interrupts', 0, struct.pack('<3I', 637, 0, 4)),
            ])
        se4 = adt.Node()
        se4.props = [('name', 0, b'se4-i2c\0'),
                     ('compatible', 0, b'qcom,i2c-geni\0'),
                     ('reg', 0, struct.pack('<QQ', 0x00890000, 0x4000)),
                     ('#address-cells', 0, struct.pack('<I', 1)),
                     ('#size-cells', 0, struct.pack('<I', 0)),
                     ('qcom,se-id', 0, struct.pack('<I', 4)),
                     ('clock-frequency', 0, struct.pack('<I', 400000)),
                     ('qcom,sda-gpio', 0, struct.pack('<I', 51)),
                     ('qcom,scl-gpio', 0, struct.pack('<I', 52)),
                     ('qcom,pin-func', 0, struct.pack('<I', 1)),
                     ('qcom,dma-mode', 0, b'fifo\0'),
                     ('qcom,irq-index', 0, struct.pack('<I', 0)),
                     ('sweet,geni-i2c-abi', 0, struct.pack('<I', 1))]
        dw = adt.Node()
        dw.props = [('name', 0, b'dw7800\0'),
                    ('compatible', 0, b'dongwoon,dw7800\0'),
                    ('reg', 0, struct.pack('<I', 0x59)),
                    ('sweet,dw7800-abi', 0, struct.pack('<I', 1))]
        cs_l = adt.Node()
        cs_l.props = [('name', 0, b'cs35l41-l\0'),
                      ('compatible', 0, b'cirrus,cs35l41\0'),
                      ('reg', 0, struct.pack('<I', 0x40)),
                      ('reset-gpio', 0, struct.pack('<I', 36)),
                      ('irq-gpio', 0, struct.pack('<I', 26)),
                      ('qcom,amp-channel', 0, struct.pack('<I', 0)),
                      ('sweet,cs35l41-abi', 0, struct.pack('<I', 1))]
        cs_r = adt.Node()
        cs_r.props = [('name', 0, b'cs35l41-r\0'),
                      ('compatible', 0, b'cirrus,cs35l41\0'),
                      ('reg', 0, struct.pack('<I', 0x41)),
                      ('reset-gpio', 0, struct.pack('<I', 36)),
                      ('irq-gpio', 0, struct.pack('<I', 125)),
                      ('qcom,amp-channel', 0, struct.pack('<I', 1)),
                      ('sweet,cs35l41-abi', 0, struct.pack('<I', 1))]
        se4.children.append(dw)
        se4.children.append(cs_l)
        se4.children.append(cs_r)
        qup0.children.append(se4)
        arm.children.append(qup0)


def derive(blob, irq_preflight=False, display_resources=False, display_noc=False, panel_pins=False, panel_touch=False, panel_identity=False, rpmh_irq=False, panel_pipeline=False, clock_provider=False, clock_diag=False, gcc=False, dispcc=False, clock_measure=False,
            clock_gate=False, clock_disable=False, clock_share=False,
            clock_vote_probe=False, clock_vote=False, clock_reset=False,
            rsc_channel=False, rsc_query=False, rsc_executor=False,
            rpmh_queue_selftest=False, rpmh_queue_cancel=False,
            rpmh_transaction_query=False, rpmh_command_group=False,
            rpmhcc=False, display_rsc_channel=False,
            display_rsc_executor=False, qupv3_2=False, baseband=False, ipa=False, wlan=False, qupv3_0=False):
    # C6-01 names the same physical page the display node already reaches. A page
    # described as 0x3000 in one node and 0x20000 in the other would make the two
    # descriptions of one block disagree, so the wider extent is requested too -
    # and that has to happen before the display node's window list is built.
    if dispcc:
        display_resources = True
    # C4-01's node names one command-DB resource and takes no window: it is
    # matched against the entry the RPMh owner already mapped, so the tree needs
    # both that owner (display resources) and the clock entry it registers into.
    if rpmhcc:
        display_resources = True
        clock_provider = True
    # C2-05 stands on both cards below it, so the two switch it needs are implied
    # here rather than trusted to every caller: a share node without them would be
    # refused at start and the image would carry a property that can do nothing.
    clock_disable = clock_disable or clock_share
    clock_gate = clock_gate or clock_disable
    # C2-06's write half votes in the page its read-only half maps, so the vote
    # implies the probe: a node that asked for the vote alone would be refused at
    # start, and the generator will not emit one.
    clock_vote_probe = clock_vote_probe or clock_vote
    # C3-02's query lives on the C3-01 channel: a tree that asked for the query
    # without the channel would carry a property nothing reads.
    if rsc_query and not rsc_channel:
        raise ValueError('--rsc-query needs --rsc-channel')
    # C3-04 has two owners or none: the channel becomes the sole writer and the
    # display node has to say so in the same tree. Asking for the delegating
    # half alone, or delegating to a channel that does not exist, would produce
    # a boot with no writer at all.
    if rsc_executor and not rsc_channel:
        raise ValueError('--rsc-executor needs --rsc-channel')
    if rsc_executor and not rpmh_irq:
        raise ValueError('--rsc-executor needs --rpmh-irq (the old owner must be told to stand down)')
    # C3-05's demonstration runs inside the display owner, which is where the
    # queue lives; without that node the property would be read by nobody.
    if rpmh_queue_selftest and not rpmh_irq:
        raise ValueError('--rpmh-queue-selftest needs --rpmh-irq (the property is read by the display owner node)')
    # C3-06's demonstration withdraws requests that the C3-05 one queued, so a
    # tree that asks for it asks for both: on its own it would have nothing to
    # take back and the boot would print a demonstration that proves nothing.
    if rpmh_queue_cancel and not rpmh_queue_selftest:
        raise ValueError('--rpmh-queue-cancel needs --rpmh-queue-selftest (it withdraws requests that demonstration queued)')
    # C3-07's demonstration asks about requests it submits itself, so it needs
    # neither of the two above: it is the first card in the chain whose tree
    # asks for one thing only.
    if rpmh_transaction_query and not rpmh_irq:
        raise ValueError('--rpmh-transaction-query needs --rpmh-irq (the property is read by the display owner node)')
    # C3-08's demonstration asks the group gate three questions and writes no
    # register, so it submits nothing and needs no flight of its own. It still
    # needs the same owner node to read the property.
    if rpmh_command_group and not rpmh_irq:
        raise ValueError('--rpmh-command-group needs --rpmh-irq (the property is read by the display owner node)')
    display_noc = display_noc or panel_pipeline
    if display_rsc_channel and not display_noc:
        raise ValueError('--display-rsc-channel needs --display-noc (or --panel-pipeline)')
    if display_rsc_executor and not display_rsc_channel:
        raise ValueError('--display-rsc-executor needs --display-rsc-channel')
    if display_rsc_executor and not display_noc:
        raise ValueError('--display-rsc-executor needs --display-noc (or --panel-pipeline)')
    display_resources = display_resources or display_noc or panel_pins or panel_touch or panel_identity or rpmh_irq
    root, end = adt.parse(blob)
    if end != len(blob) or b'lge,mh2lm\0' not in (root.prop('compatible') or b''):
        raise ValueError('expected a complete MH2LM ADT')
    arm = next(n for n in root.children if n.name == 'arm-io')
    expected = struct.pack('<QQQ', 0, SOC_BASE, 0x100000000 - SOC_BASE)
    if arm.prop('ranges') != expected:
        raise ValueError('unexpected arm-io ranges; refusing to replace translations')
    # The GIC node must describe the driver personality and the redistributor
    # independently of the reg cell order. Older base ADTs predate both; make
    # every derived ADT carry them so the controller can match and start.
    gic = next((n for n in arm.children if n.name == 'gic'), None)
    if gic is not None:
        props = dict((k, v) for k, f, v in gic.props)
        if b'sweet,gicv3\0' not in (props.get('compatible') or b''):
            gic.props = [(k, f,
                          b'sweet,gicv3\0arm,gic-v3\0' if k == 'compatible' else v)
                         for k, f, v in gic.props]
            props = dict((k, v) for k, f, v in gic.props)
        if '#interrupt-cells' not in props:
            gic.props.append(('#interrupt-cells', 0, struct.pack('<I', 3)))
        if 'redistributor' not in props:
            # Only a 4-cell reg (GICD + GICR windows) can supply the
            # redistributor; a minimal audit tree may carry just GICD.
            reg = struct.unpack('<%dQ' % (len(props['reg']) // 8), props['reg'])
            if len(reg) >= 4:
                gic.props.append(('redistributor', 0,
                                  struct.pack('<QQ', reg[2], reg[3])))
    if any(n.name in ('mdss', 'display-rpmh', 'panel-pins', 'panel-touch') for n in arm.children):
        raise ValueError('display resource node already exists')
    # GCC's 0x10b000 page is below SOC_BASE. Add a disjoint low-PA alias;
    # never underflow an unsigned reg address or change the original range.
    arm.props = [(k, f, v + struct.pack('<QQQ', LOW_ALIAS, 0, SOC_BASE)
                  if k == 'ranges' else v) for k, f, v in arm.props]
    def encode(windows):
        return b''.join(struct.pack('<QQ', pa-SOC_BASE if pa >= SOC_BASE else LOW_ALIAS+pa, size)
                        for pa, size in windows)
    # TLMMGPIOController matches this node (IONameMatch qcom,tlmm-sm8150) and
    # maps the four windows as its tile table. Idempotent: a base ADT that
    # already carries the node is left alone.
    def gic_phandle():
        gic = next((n for n in arm.children if n.name == 'gic'), None)
        if gic is None:
            return 0
        ph = dict((k, v) for k, f, v in gic.props).get('AAPL,phandle')
        return struct.unpack('<I', ph)[0] if ph is not None and len(ph) == 4 else 0

    if not any(n.name == 'tlmm' for n in arm.children):
        tlmm = adt.Node()
        tlmm.props = [('name', 0, b'tlmm\0'),
                      ('compatible', 0, b'qcom,tlmm-sm8150\0'),
                      ('gpio-controller', 0, b''),
                      ('#gpio-cells', 0, struct.pack('<I', 2)),
                      ('qcom,pin-count', 0, struct.pack('<I', 175)),
                      ('reg', 0, encode(TLMM_WINDOWS))]
        # The summary line: one GIC SPI aggregates every pad. Until the
        # controller claims it, the client that asks for a pad interrupt owns
        # it; sweetgpioirq=1 moves that ownership here.
        ph = gic_phandle()
        if ph:
            tlmm.props.extend([
                ('interrupt-parent', 0, struct.pack('<I', ph)),
                ('interrupts', 0, struct.pack('<III', 240, 0, 4)),
            ])
        arm.children.append(tlmm)
    windows = list(WINDOWS)
    if display_resources:
        windows[1] = (windows[1][0], 0x20000)  # includes GDSC/clamp, never a second writer
    if irq_preflight or display_resources:
        windows.extend(IRQ_WINDOWS)
    if display_resources:
        windows.append(PHY_WINDOW)
    if display_noc:
        windows.extend(NOC_WINDOWS)
    if panel_pipeline:
        # Append-only mode7 ABI: LM0, PP0, VIG0 CSC10 opmode.
        windows.extend(((0x0ae45000, 0x320), (0x0ae71000, 0xd4), (0x0ae06a00, 4)))
    regs = encode(windows)
    mdss = adt.Node()
    mdss.props = [('name', 0, b'mdss\0'), ('compatible', 0, b'sweet,mdss\0'),
                  ('reg', 0, regs),
                  # Metadata only. F3 must validate and wire the interrupt
                  # controller before publishing standard interrupt properties.
                  ('sweet,mdss-intid', 0, struct.pack('<I', 115))]
    arm.children.append(mdss)
    if panel_pipeline:
        mdss.props.append(('sweet,display-pipeline-abi', 0, struct.pack('<I', 1)))
    if panel_identity:
        # ABI placeholder only. No CLI option can preselect a revision: the
        # DarwinBoot adapter replaces this from ABL's live /chosen/bootargs before XNU.
        mdss.props.append(('sweet,panel-identity', 0, bytes(96)))
    if display_noc:
        mdss.props.append(('sweet,display-noc-abi', 0, struct.pack('<I', 1)))
        mdss.props.append(('sweet,display-noc-irq-abi', 0, struct.pack('<I', 1)))
        mdss.props.append(('sweet,display-noc-intid', 0, struct.pack('<I', 161)))
        if display_rsc_executor:
            # C6-13: tree-selected single owner for display RSC/TCS/wrapper and
            # INTID 161. SweetMDSS keeps its BCM aggregation/compatibility layer
            # but does not map fMaps[13..15] or claim INTID 161; display
            # IOQcomRSCChannel becomes the sole physical writer and IRQ owner.
            mdss.props.append(('sweet,display-noc-delegated', 0, struct.pack('<I', 1)))
    if display_resources:
        mdss.props.append(('sweet,display-resource-abi', 0, struct.pack('<I', 1)))
        rpmh = adt.Node()
        rpmh.props = [('name', 0, b'display-rpmh\0'), ('compatible', 0, b'sweet,rpmh\0'),
                      ('reg', 0, encode(RPMH_WINDOWS + (IRQ_WINDOWS[-1:] if rpmh_irq else ()))),
                      ('sweet,rpmh-abi', 0, struct.pack('<I', 1))]
        if rpmh_irq:
            # Explicit append-only extension. Mode2 uses GIC callback + native
            # event/workloop; metadata-only and old ABI output stay unchanged.
            rpmh.props.extend([('sweet,rpmh-irq-abi', 0, struct.pack('<I', 1)),
                               ('sweet,rpmh-intid', 0, struct.pack('<I', 37))])
        if rsc_executor:
            # C3-04: this node keeps its ranges and its INTID, but no longer
            # writes through them - the channel owns the array and the
            # completion line for this boot. The range list is left exactly as
            # shipped so a rollback only has to drop this property.
            rpmh.props.append(('sweet,rpmh-executor-delegated', 0, struct.pack('<I', 1)))
        if rpmh_queue_selftest:
            # C3-05: one boot-time demonstration of the bounded submission
            # queue. Absent by default, and exactly 1 when present - the driver
            # treats every other length or value as "do not run".
            rpmh.props.append(('sweet,rpmh-queue-selftest', 0, struct.pack('<I', 1)))
        if rpmh_queue_cancel:
            # C3-06: the same boot also takes two waiting requests back, which
            # only exists because the property above made the queue run.
            rpmh.props.append(('sweet,rpmh-queue-cancel', 0, struct.pack('<I', 1)))
        if rpmh_transaction_query:
            # C3-07: one boot-time demonstration of the per-transaction record.
            # It submits its own requests, so it neither needs nor implies the
            # queue demonstration above - and a tree that asks only for this one
            # reads as one demonstration, not as two.
            rpmh.props.append(('sweet,rpmh-transaction-query', 0, struct.pack('<I', 1)))
        if rpmh_command_group:
            # C3-08: the boundary of one ordered command group, asked rather
            # than performed - it names the limit and refuses one more without
            # touching a register, so it can share a boot with any other
            # demonstration and cannot be mistaken for one of them.
            rpmh.props.append(('sweet,rpmh-command-group', 0, struct.pack('<I', 1)))
        arm.children.append(rpmh)
    if rsc_channel:
        # C3-01: a second, read-only reader of the apps RSC. It carries the same
        # three ranges as the display owner and no GIC range at all, so this node
        # cannot describe a second interrupt listener even by accident; the
        # completion ABI is metadata the channel reports and never arms.
        rsc = adt.Node()
        # C3-04 adds the GIC range the channel owns once it executes; every
        # earlier mode keeps the three ranges, so nothing here can listen.
        rsc_ranges = RPMH_WINDOWS + IRQ_WINDOWS[-1:] if rsc_executor else RPMH_WINDOWS
        rsc.props = [('name', 0, b'rsc-channel\0'),
                     ('compatible', 0, b'sweet,rsc-channel\0'),
                     ('reg', 0, encode(rsc_ranges)),
                     ('sweet,rsc-abi', 0, struct.pack('<I', 1)),
                     ('sweet,rsc-irq-abi', 0, struct.pack('<I', 1)),
                     ('sweet,rsc-intid', 0, struct.pack('<I', 37))]
        if rsc_executor:
            # C3-04: the range list above now names the completion window, so the
            # node states who it is for this boot. The property is the switch the
            # driver reads; the ranges only say what it may map once it is on.
            rsc.props.append(('sweet,rsc-executor', 0, struct.pack('<I', 1)))
        if rsc_query:
            # C3-02: permission to ask the command DB about one known resource.
            # Its own versioned opt-in, so a tree that keeps the C3-01 read
            # budget keeps exactly that budget and emits no query row.
            rsc.props.append(('sweet,rsc-query', 0, struct.pack('<I', 1)))
        arm.children.append(rsc)
    if display_rsc_channel and not any(n.name == 'display-rsc-channel' for n in arm.children):
        # C6-11 / C6-13: second independent IOQcomRSCChannel instance for the
        # display RSC (MDSS RSCC, DRV0, 0x0af20000/0x0af21c00/0x0af30000,
        # INTID 161). Without --display-rsc-executor (C6-11), carries 3 ranges
        # and stays read-only. With --display-rsc-executor (C6-13), appends the
        # GIC range and sweet,rsc-executor=1 so the channel becomes the sole
        # display RSC hardware writer and INTID 161 owner.
        drsc = adt.Node()
        drsc_ranges = NOC_WINDOWS + IRQ_WINDOWS[-1:] if display_rsc_executor else NOC_WINDOWS
        drsc.props = [('name', 0, b'display-rsc-channel\0'),
                      ('compatible', 0, b'sweet,display-rsc-channel\0'),
                      ('reg', 0, encode(drsc_ranges)),
                      ('sweet,rsc-abi', 0, struct.pack('<I', 1)),
                      ('sweet,rsc-role', 0, struct.pack('<I', 1)),
                      ('sweet,rsc-drv-id', 0, struct.pack('<I', 0)),
                      ('sweet,rsc-irq-abi', 0, struct.pack('<I', 1)),
                      ('sweet,rsc-intid', 0, struct.pack('<I', 161))]
        if display_rsc_executor:
            drsc.props.append(('sweet,rsc-executor', 0, struct.pack('<I', 1)))
        arm.children.append(drsc)
    if panel_pins:
        pins = adt.Node()
        pins.props = [('name', 0, b'panel-pins\0'), ('compatible', 0, b'sweet,panel-pins\0'),
                      ('sweet,panel-pins-abi', 0, struct.pack('<I', 1))]
        arm.children.append(pins)
    if panel_touch:
        touch = adt.Node()
        touch.props = [('name', 0, b'panel-touch\0'), ('compatible', 0, b'sweet,touch-panel\0'),
                       ('sweet,touch-panel-abi', 0, struct.pack('<I', 1))]
        # The facade registers this GIC line through the provider nub; the
        # specifier is <INTID TYPE FLAGS> and the GIC is the interrupt parent.
        # With sweetgpioirq=1 the TLMM controller owns the same line and this
        # property is the fallback path only.
        gic_ph = gic_phandle()
        if not gic_ph:
            raise ValueError('panel-touch needs the gic node and its phandle')
        touch.props.extend([
            ('interrupt-parent', 0, struct.pack('<I', gic_ph)),
            ('interrupts', 0, struct.pack('<III', 240, 0, 4)),
        ])
        arm.children.append(touch)
    # C2-04 retracts the enable C2-03 stores, so it cannot be requested without
    # that gate: a tree that asks for a disable alone is a tree the backend
    # refuses, and the generator will not emit one.
    if clock_disable:
        clock_gate = True
    if (clock_diag or gcc or dispcc or clock_measure or clock_gate
            or clock_vote_probe or clock_reset):
        clock_provider = True
    gcc = gcc or clock_measure or clock_gate or clock_vote_probe or clock_reset
    if clock_provider:
        # C1: one clock entry personality. The node carries no reg and no
        # window: every controller window stays with its own CC backend, so
        # this opt-in cannot introduce a second mapper or a write path.
        clock = adt.Node()
        clock.props = [('name', 0, b'clock\0'),
                       ('compatible', 0, b'sweet,clock-provider\0'),
                       ('sweet,clock-abi', 0, struct.pack('<I', 1))]
        if clock_diag:
            # The firmware rejects a boot-argument list past 607 bytes, so the
            # diagnostic backend has to be requested from the device tree.
            clock.props.append(('sweet,clock-diag', 0, struct.pack('<I', 1)))
        arm.children.append(clock)
    if gcc and not any(n.name == 'gcc' for n in arm.children):
        # C2: the read-only GCC backend windows. No window overlaps a writer:
        # the 0x10b000 page is mapped read-only by the display backend and
        # stays that way, the other three have no owner in this tree.
        gcc_node = adt.Node()
        gcc_node.props = [('name', 0, b'gcc\0'),
                          ('compatible', 0, b'sweet,gcc\0'),
                          ('sweet,gcc-abi', 0, struct.pack('<I', 1)),
                          ('sweet,gcc-variant', 0, struct.pack('<I', 0x8150)),
                          ('reg', 0, encode(GCC_WINDOWS + GCC_PROBE_WINDOW
                                            if clock_vote_probe or clock_reset
                                            else GCC_WINDOWS))]
        if clock_measure:
            # C2-08 is the first candidate that writes hardware, so it is opt-in
            # from the device tree: the default image keeps the zero-write ring.
            gcc_node.props.append(('sweet,clock-measure', 0, struct.pack('<I', 1)))
        if clock_gate:
            # C2-03 gates a branch. It is a separate opt-in from the measurement:
            # either can be requested alone, and both can ride together.
            gcc_node.props.append(('sweet,clock-gate', 0, struct.pack('<I', 1)))
        if clock_disable:
            # C2-04 withdraws that enable again and hands the demand back. The
            # property therefore never travels alone: the gate stays beside it,
            # and the backend cross-checks the pair before any window is read.
            gcc_node.props.append(('sweet,clock-disable', 0, struct.pack('<I', 1)))
        if clock_share:
            # C2-05 shares the enable the gate opened between two consumers and
            # lets the last of them do the withdraw C2-04 verified. It replaces
            # the single-consumer pass, so one boot makes three stores either way.
            gcc_node.props.append(('sweet,clock-share', 0, struct.pack('<I', 1)))
        if clock_vote_probe:
            # C2-06 maps the voted page and reads it; it stores nothing, so this
            # opt-in can ride on any image that carries the GCC node. The window
            # it needs is the fifth range appended above.
            gcc_node.props.append(('sweet,clock-vote-probe', 0, struct.pack('<I', 1)))
        if clock_vote:
            # C2-06's write half is a separate opt-in so the read-only probe image
            # keeps its zero-write ring: this property is the only thing that
            # makes the fifth page reachable by the store path.
            gcc_node.props.append(('sweet,clock-vote', 0, struct.pack('<I', 1)))
        if clock_reset:
            # C2-07 pulses the NPU reset block, which lives on the same fifth
            # range and on a word no other card touches. It maps the page for
            # itself, so it implies neither the probe nor the vote - a node that
            # carried both would be refused at start.
            gcc_node.props.append(('sweet,clock-reset', 0, struct.pack('<I', 1)))
        arm.children.append(gcc_node)
    if dispcc and not any(n.name == 'dispcc' for n in arm.children):
        # C6: the read-only DISPCC backend. It carries the block's window so the
        # backend can prove the resource it was matched against is the block the
        # tree means, and it carries no window the display backend does not
        # already have. Both nodes name the page on purpose: mdss is the writer
        # (GDSC/clamp), this one never dereferences the mapping - the class has
        # no store path at all - so the single-writer rule still holds.
        dispcc_node = adt.Node()
        dispcc_node.props = [('name', 0, b'dispcc\0'),
                             ('compatible', 0, b'sweet,dispcc\0'),
                             ('sweet,dispcc-abi', 0, struct.pack('<I', 1)),
                             ('sweet,dispcc-variant', 0, struct.pack('<I', 0x8150)),
                             ('reg', 0, encode(((0x0af00000, 0x20000),)))]
        arm.children.append(dispcc_node)
    if rpmhcc and not any(n.name == 'rpmhcc' for n in arm.children):
        # C4-01: the vote backend. It declares no reg range at all - the only
        # page it needs is the command DB, which the RPMh owner maps and keeps,
        # and a second mapper would be a second owner. The name and class are
        # the node's own claim and must agree with both the vendor table and the
        # DB entry, so carrying them here is what makes a disagreement visible
        # instead of silent.
        rpmhcc_node = adt.Node()
        rpmhcc_node.props = [('name', 0, b'rpmhcc\0'),
                             ('compatible', 0, b'sweet,rpmhcc\0'),
                             ('sweet,rpmhcc-abi', 0, struct.pack('<I', 1)),
                             ('sweet,rpmhcc-variant', 0, struct.pack('<I', 0x8150)),
                             ('sweet,rpmhcc-clock-name', 0, b'xo.lvl\0'),
                             ('sweet,rpmhcc-clock-class', 0, struct.pack('<I', 3)),
                             # C4-04: the second name over the same command-DB
                             # resource. It is a name, not a second resource: the
                             # pair is aggregated on one address, so a node that
                             # renamed it would be describing one clock twice.
                             ('sweet,rpmhcc-alias-name', 0, b'xo.lvl.ao\0')]
        arm.children.append(rpmhcc_node)
    if qupv3_2:
        # Platform ADT-ization (0221): standard /arm-io nodes for PDC, apps_smmu,
        # QUPv3_2 GCC clocks, HLOS GPII 1 DMA, USB DWC3 (L2-3a), and UFS HCI
        # (L2-4a, 0-write shell). Opt-in under --qupv3-2 so ADT_DISPCC stays
        # bit-exact.
        if not any(n.name == 'pdc' for n in arm.children):
            pdc_node = adt.Node()
            pdc_node.props = [('name', 0, b'pdc\0'),
                              ('compatible', 0, b'qcom,sm8150-pdc\0'),
                              ('reg', 0, encode(((0x0b220000, 0x400),))),
                              ('sweet,pdc-abi', 0, struct.pack('<I', 1))]
            arm.children.append(pdc_node)
        if not any(n.name == 'apps-smmu' for n in arm.children):
            smmu_node = adt.Node()
            smmu_node.props = [('name', 0, b'apps-smmu\0'),
                               ('compatible', 0, b'qcom,sm8150-apps-smmu\0'),
                               ('reg', 0, encode(((0x15000000, 0x2000),))),
                               ('sweet,smmu-abi', 0, struct.pack('<I', 1))]
            arm.children.append(smmu_node)
        if not any(n.name == 'gpu-smmu' for n in arm.children):
            # S5: Adreno 640 / GMU kgsl_smmu (0x02ca0000, 0x10000) + GCC GPU clock
            # status page (0x00171000, read-only gate check so unclocked GPU MMIO is
            # never touched at boot). Opt-in under --qupv3-2; ADT_DISPCC stays bit-exact.
            gsmmu_node = adt.Node()
            gsmmu_node.props = [('name', 0, b'gpu-smmu\0'),
                                ('compatible', 0, b'qcom,sm8150-gpu-smmu\0'),
                                ('reg', 0, encode(((0x02ca0000, 0x10000),
                                                   (0x00171000, 0x1000)))),
                                ('sweet,smmu-abi', 0, struct.pack('<I', 1))]
            arm.children.append(gsmmu_node)
        if not any(n.name == 'qup2-clock' for n in arm.children):
            qclk_node = adt.Node()
            qclk_node.props = [('name', 0, b'qup2-clock\0'),
                               ('compatible', 0, b'qcom,sm8150-qup2-clock\0'),
                               ('reg', 0, encode(((0x0011e000, 0x1000),
                                                  (0x00152000, 0x1000)))),
                               ('sweet,qup-clock-abi', 0, struct.pack('<I', 1))]
            arm.children.append(qclk_node)
        if not any(n.name == 'gpi-dma2' for n in arm.children):
            gpi_node = adt.Node()
            gpi_node.props = [('name', 0, b'gpi-dma2\0'),
                              ('compatible', 0, b'qcom,sm8150-gpi-dma2\0'),
                              ('reg', 0, encode(((0x00c24000, 0x4000),))),
                              ('qcom,gpii', 0, struct.pack('<I', 1)),
                              ('sweet,gpi-dma-abi', 0, struct.pack('<I', 1))]
            arm.children.append(gpi_node)
        if not any(n.name == 'usb-dwc3' for n in arm.children):
            # L2-3a: SM8150 primary DWC3 core, QSCRATCH wrapper, QUSB2 Femto v2
            # PHY, and strictly disjoint GCC USB pages (0x0010f000 + 0x0018c000).
            usb_node = adt.Node()
            usb_node.props = [('name', 0, b'usb-dwc3\0'),
                              ('compatible', 0, b'qcom,sm8150-dwc3\0'),
                              ('reg', 0, encode(((0x0a600000, 0xd000),
                                                 (0x0a6f8800, 0x100),
                                                 (0x088e2000, 0x400),
                                                 (0x0010f000, 0x1000),
                                                 (0x0018c000, 0x1000)))),
                              ('sweet,dwc3-abi', 0, struct.pack('<I', 1))]
            arm.children.append(usb_node)
        if not any(n.name == 'ufshci' for n in arm.children):
            # U1/U2: Unified IOQcomUFS controller on 0x01d84000/0x3000 with
            # SM8150 UFSHCI GIC SPI 265 (INTID 297, level-high).
            ufs_node = adt.Node()
            ufs_node.props = [('name', 0, b'ufshci\0'),
                              ('compatible', 0, b'qcom,sm8150-ufshci\0'),
                              ('reg', 0, encode(((0x01d84000, 0x3000),))),
                              ('sweet,ufshci-abi', 0, struct.pack('<I', 1))]
            ph = gic_phandle()
            if ph:
                ufs_node.props.extend([
                    ('interrupt-parent', 0, struct.pack('<I', ph)),
                    ('interrupts', 0, struct.pack('<III', 297, 0, 4)),
                ])
            arm.children.append(ufs_node)
        if not any(n.name == 'pm8150-rtc' for n in arm.children):
            # RTC-1 (0228): Standard IOKit PM8150 SPMI RTC (USID 0, 0x6000,
            # read-only per pm8150.dtsi qcom,qpnp-rtc-write = <0>).
            rtc_node = adt.Node()
            rtc_node.props = [('name', 0, b'pm8150-rtc\0'),
                              ('compatible', 0, b'qcom,pm8150-rtc\0'),
                              ('sweet,rtc-sid', 0, struct.pack('<I', 0)),
                              ('sweet,rtc-base', 0, struct.pack('<I', 0x6000)),
                              ('sweet,rtc-abi', 0, struct.pack('<I', 1))]
            arm.children.append(rtc_node)
        if not any(n.name == 'qcom-scm' for n in arm.children):
            # H0 (0244): Qualcomm SM8150 TrustZone SCM (SMC64 SiP service, 0 MMIO).
            scm_node = adt.Node()
            scm_node.props = [('name', 0, b'qcom-scm\0'),
                              ('compatible', 0, b'qcom,sm8150-scm\0'),
                              ('sweet,scm-abi', 0, struct.pack('<I', 1))]
            arm.children.append(scm_node)
        if not any(n.name == 'tcsr-mutex' for n in arm.children):
            # H1a (0244): SM8150 TCSR hardware spinlock bank (0x01f40000 / 0x20000,
            # stride 0x1000, lock #3 = SMEM remote mutex at 0x01f43000).
            tcsr_node = adt.Node()
            tcsr_node.props = [('name', 0, b'tcsr-mutex\0'),
                               ('compatible', 0, b'qcom,sm8150-tcsr-mutex\0'),
                               ('reg', 0, encode(((0x01f40000, 0x20000),))),
                               ('sweet,tcsr-mutex-abi', 0, struct.pack('<I', 1))]
            arm.children.append(tcsr_node)
        if not any(n.name == 'smem' for n in arm.children):
            # H1b (0244): LG G8X SM8150 SMEM v12 shared memory (0x86000000 / 2 MiB,
            # mapped WCOMB via ml_io_map_unmappable; strictly 0 writes at start).
            smem_node = adt.Node()
            smem_node.props = [('name', 0, b'smem\0'),
                               ('compatible', 0, b'qcom,sm8150-smem\0'),
                               ('reg', 0, encode(((0x86000000, 0x200000),))),
                               ('sweet,smem-abi', 0, struct.pack('<I', 1))]
            arm.children.append(smem_node)
        if not any(n.name == 'apcs-ipc' for n in arm.children):
            # H2a (0245): SM8150 APCS HMSS Global IPC doorbell block (0x17c00000 / 0x1000,
            # IPC write-1-to-ring register at +0x0c; strictly 0 writes at start).
            apcs_node = adt.Node()
            apcs_node.props = [('name', 0, b'apcs-ipc\0'),
                               ('compatible', 0, b'qcom,sm8150-apcs-hmss-global\0'),
                               ('reg', 0, encode(((0x17c00000, 0x1000),))),
                               ('sweet,apcs-ipc-offset', 0, struct.pack('<I', 0x0c)),
                               ('sweet,apcs-abi', 0, struct.pack('<I', 1))]
            arm.children.append(apcs_node)
        if not any(n.name == 'aop-qmp' for n in arm.children):
            # H2b (0245): SM8150 AOSS QMP AOP mailbox (MSGRAM 0x0c300000 / 0x1000,
            # APCS TX doorbell bit 0, RX GIC SPI 389 -> INTID 421 edge-rising).
            qmp_node = adt.Node()
            qmp_node.props = [('name', 0, b'aop-qmp\0'),
                              ('compatible', 0, b'qcom,sm8150-qmp-aop\0'),
                              ('reg', 0, encode(((0x0c300000, 0x1000),))),
                              ('sweet,qmp-doorbell-bit', 0, struct.pack('<I', 0)),
                              ('sweet,qmp-abi', 0, struct.pack('<I', 1))]
            ph = gic_phandle()
            if ph:
                qmp_node.props.extend([
                    ('interrupt-parent', 0, struct.pack('<I', ph)),
                    ('interrupts', 0, struct.pack('<III', 421, 0, 1)),
                ])
            arm.children.append(qmp_node)
        if not any(n.name == 'smp2p' for n in arm.children):
            # H3 (0246): SM8150 4-edge SMP2P (MPSS/ADSP/SLPI/CDSP) with edge-rising GIC SPIs:
            #   source 0: MPSS SPI 451 -> INTID 483
            #   source 1: ADSP SPI 158 -> INTID 190
            #   source 2: SLPI SPI 172 -> INTID 204
            #   source 3: CDSP SPI 576 -> INTID 608
            smp2p_node = adt.Node()
            smp2p_node.props = [('name', 0, b'smp2p\0'),
                                ('compatible', 0, b'qcom,sm8150-smp2p\0'),
                                ('sweet,smp2p-abi', 0, struct.pack('<I', 1))]
            ph = gic_phandle()
            if ph:
                smp2p_node.props.extend([
                    ('interrupt-parent', 0, struct.pack('<I', ph)),
                    ('interrupts', 0, struct.pack('<12I',
                                                  483, 0, 1,
                                                  190, 0, 1,
                                                  204, 0, 1,
                                                  608, 0, 1)),
                ])
            arm.children.append(smp2p_node)
        if not any(n.name == 'glink' for n in arm.children):
            # H4 (0247): SM8150 4-edge GLINK-SMEM (MPSS/ADSP/SLPI/CDSP) with edge-rising GIC SPIs:
            #   source 0: MPSS SPI 449 -> INTID 481
            #   source 1: ADSP SPI 156 -> INTID 188
            #   source 2: SLPI SPI 170 -> INTID 202
            #   source 3: CDSP SPI 574 -> INTID 606
            glink_node = adt.Node()
            glink_node.props = [('name', 0, b'glink\0'),
                                ('compatible', 0, b'qcom,sm8150-glink\0'),
                                ('sweet,glink-abi', 0, struct.pack('<I', 1))]
            ph = gic_phandle()
            if ph:
                glink_node.props.extend([
                    ('interrupt-parent', 0, struct.pack('<I', ph)),
                    ('interrupts', 0, struct.pack('<12I',
                                                  481, 0, 1,
                                                  188, 0, 1,
                                                  202, 0, 1,
                                                  606, 0, 1)),
                ])
            arm.children.append(glink_node)
        if not any(n.name == 'qrtr' for n in arm.children):
            # H5 (0248): SM8150 QRTR multi-edge IPC router over GLINK "IPCRTR"
            # (APPS local-node = 1, MPSS = node 0 tracked via explicit peerKnown).
            qrtr_node = adt.Node()
            qrtr_node.props = [('name', 0, b'qrtr\0'),
                               ('compatible', 0, b'qcom,sm8150-qrtr\0'),
                               ('sweet,qrtr-abi', 0, struct.pack('<I', 1)),
                               ('sweet,qrtr-local-node', 0, struct.pack('<I', 1))]
            arm.children.append(qrtr_node)
        if not any(n.name == 'qcom-pil' for n in arm.children):
            # P0 (0249): SM8150 Peripheral Image Loader (IOQcomPIL) with LG G8X +18 MiB
            # carve-out table and LUN 4 modem_a read-only FAT/ELF dry-run verifier.
            pil_node = adt.Node()
            pil_node.props = [('name', 0, b'qcom-pil\0'),
                              ('compatible', 0, b'qcom,sm8150-pil\0'),
                              ('sweet,pil-abi', 0, struct.pack('<I', 1))]
            arm.children.append(pil_node)
        if not any(n.name == 'icnss' for n in arm.children):
            # W0 (0257): Qualcomm SM8150 WCN3990 Integrated Wi-Fi (ICNSS SNOC):
            #   - SNOC MMIO 0x18800000 / 0x800000 (8 MiB)
            #   - 12 CE GIC SPIs 414..425 -> INTIDs 446..457 (level-high, flags=4)
            #   - apps_smmu SID 0x0640 / mask 0x1, IOVA arena 0xA0000000 / 256 MiB
            #   - LG G8X pil_wlan_fw_mem MSA region 0x8BC00000 / 0x180000 (1.5 MiB)
            icnss_node = adt.Node()
            icnss_node.props = [('name', 0, b'icnss\0'),
                                ('compatible', 0, b'qcom,sm8150-icnss\0'),
                                ('reg', 0, encode(((0x18800000, 0x800000),))),
                                ('sweet,icnss-abi', 0, struct.pack('<I', 1)),
                                ('sweet,icnss-sid', 0, struct.pack('<I', 0x0640)),
                                ('sweet,icnss-sid-mask', 0, struct.pack('<I', 0x0001)),
                                ('sweet,icnss-msa-base', 0, struct.pack('<Q', 0x8bc00000)),
                                ('sweet,icnss-msa-size', 0, struct.pack('<Q', 0x00180000)),
                                ('sweet,icnss-iova-base', 0, struct.pack('<Q', 0xa0000000)),
                                ('sweet,icnss-iova-size', 0, struct.pack('<Q', 0x10000000))]
            ph = gic_phandle()
            if ph:
                ce_irqs = []
                for intid in range(446, 458):
                    ce_irqs.extend((intid, 0, 4))
                icnss_node.props.extend([
                    ('interrupt-parent', 0, struct.pack('<I', ph)),
                    ('interrupts', 0, struct.pack('<36I', *ce_irqs)),
                ])
            arm.children.append(icnss_node)
        if not any(n.name == 'gpucc' for n in arm.children):
            # G0/G1 (0300): Qualcomm SM8150 GPUCC (0x02c90000/0x9000) + GCC GPU clock/GPLL0/IREF pages.
            # Opt-in under --qupv3-2 so ADT_DISPCC stays bit-exact.
            gpucc_node = adt.Node()
            gpucc_node.props = [('name', 0, b'gpucc\0'),
                                ('compatible', 0, b'qcom,sm8150-gpucc\0'),
                                ('reg', 0, encode(((0x02c90000, 0x9000),
                                                   (0x00171000, 0x1000),
                                                   (0x00152000, 0x1000),
                                                   (0x0018c000, 0x1000)))),
                                ('sweet,gpucc-abi', 0, struct.pack('<I', 1))]
            arm.children.append(gpucc_node)
        if not any(n.name == 'adreno-gpu' for n in arm.children):
            # G0 (0300): LG G8X (mh2lm / SM8150 V2) Adreno 640 (0x06040001, 1 MiB GMEM):
            #   - Core 0x02c00000/0x40000, CX DBGC 0x02c61000/0x800, GMU 0x02c6a000/0x30000
            #   - SM8150 V2 PDC CFG 0x0b290000/0x10000, PDC SEQ 0x0b490000/0x10000
            #   - QFPROM speed-bin fuse page 0x00784000/0x1000 (reg at +0x130 -> 0x00784130)
            #   - LG G8X dtbo_a pil_gpu_mem ZAP carve-out: 0x99915000 / 0x2000, PAS ID 13
            #   - GIC SPIs: GPU core SPI 300 (332), GMU HFI SPI 304 (336), GMU AO SPI 305 (337)
            gpu_node = adt.Node()
            gpu_node.props = [('name', 0, b'adreno-gpu\0'),
                              ('compatible', 0, b'qcom,adreno-640\0'),
                              ('reg', 0, encode(((0x02c00000, 0x40000),
                                                 (0x02c61000, 0x800),
                                                 (0x02c6a000, 0x30000),
                                                 (0x0b290000, 0x10000),
                                                 (0x0b490000, 0x10000),
                                                 (0x00784000, 0x1000)))),
                              ('sweet,gpu-abi', 0, struct.pack('<I', 1)),
                              ('sweet,gpu-chip-id', 0, struct.pack('<I', 0x06040001)),
                              ('sweet,gpu-gmem-size', 0, struct.pack('<I', 0x00100000)),
                              ('sweet,gpu-zap-base', 0, struct.pack('<Q', 0x99915000)),
                              ('sweet,gpu-zap-size', 0, struct.pack('<Q', 0x00002000)),
                              ('sweet,gpu-zap-pas-id', 0, struct.pack('<I', 13)),
                              ('sweet,gpu-qfprom-speedbin-off', 0, struct.pack('<I', 0x130)),
                              ('sweet,gpu-smmu-sid-user', 0, struct.pack('<I', 0x0000)),
                              ('sweet,gpu-smmu-mask-user', 0, struct.pack('<I', 0x0401)),
                              ('sweet,gpu-smmu-sid-gmu', 0, struct.pack('<I', 0x0005)),
                              ('sweet,gpu-smmu-mask-gmu', 0, struct.pack('<I', 0x0400))]
            ph = gic_phandle()
            if ph:
                gpu_node.props.extend([
                    ('interrupt-parent', 0, struct.pack('<I', ph)),
                    ('interrupts', 0, struct.pack('<9I',
                                                  332, 0, 4,
                                                  336, 0, 4,
                                                  337, 0, 4)),
                ])
            arm.children.append(gpu_node)
        if not any(n.name == 'spmi-mux' for n in arm.children):
            # Shared PMIC SPMI interrupt mux (GIC SPI 481 / INTID 513, PDC pin 1).
            mux_node = adt.Node()
            mux_node.props = [('name', 0, b'spmi-mux\0'),
                              ('compatible', 0, b'qcom,sm8150-spmi-mux\0'),
                              ('sweet,spmi-mux-abi', 0, struct.pack('<I', 1))]
            arm.children.append(mux_node)
        if not any(n.name == 'pm8150b-adc5' for n in arm.children):
            # PM8150B ADC5 measurement provider (SID 2, 0x3100/0x3700 via SPMI mux).
            adc5_node = adt.Node()
            adc5_node.props = [('name', 0, b'pm8150b-adc5\0'),
                               ('compatible', 0, b'qcom,pm8150b-adc5\0'),
                               ('sweet,adc5-abi', 0, struct.pack('<I', 1))]
            arm.children.append(adc5_node)
        if not any(n.name == 'pmic-keys' for n in arm.children):
            # PM8150 PON/GPIO physical keys (Power / Vol+ / Vol- via SPMI mux).
            keys_node = adt.Node()
            keys_node.props = [('name', 0, b'pmic-keys\0'),
                               ('compatible', 0, b'qcom,pm8150-keys\0'),
                               ('sweet,keys-abi', 0, struct.pack('<I', 1))]
            arm.children.append(keys_node)
    if qupv3_2 and not any(n.name == 'qupv3-2' for n in arm.children):
        # Q2/Q3/G3: ADT-driven QUPv3_2 wrapper (0x00cc0000) with child generic
        # GENI SE17 I2C controller (0x00c80000, 400 kHz, gpio55/56 func=1,
        # HLOS GPII 1). Opt-in only so existing ADT hashes stay bit-exact.
        qup2 = adt.Node()
        qup2.props = [('name', 0, b'qupv3-2\0'),
                      ('compatible', 0, b'qcom,qupv3-geni-se\0'),
                      ('reg', 0, encode(((0x00cc0000, 0x6000),))),
                      ('#address-cells', 0, struct.pack('<I', 2)),
                      ('#size-cells', 0, struct.pack('<I', 2)),
                      ('ranges', 0, b''),
                      ('qcom,wrapper-id', 0, struct.pack('<I', 2)),
                      ('sweet,qupv3-abi', 0, struct.pack('<I', 1))]
        se17 = adt.Node()
        se17.props = [('name', 0, b'se17-i2c\0'),
                      ('compatible', 0, b'qcom,i2c-geni\0'),
                      ('reg', 0, struct.pack('<QQ', 0x00c80000, 0x4000)),
                      ('#address-cells', 0, struct.pack('<I', 1)),
                      ('#size-cells', 0, struct.pack('<I', 0)),
                      ('qcom,se-id', 0, struct.pack('<I', 0)),
                      ('clock-frequency', 0, struct.pack('<I', 400000)),
                      ('qcom,sda-gpio', 0, struct.pack('<I', 55)),
                      ('qcom,scl-gpio', 0, struct.pack('<I', 56)),
                      ('qcom,pin-func', 0, struct.pack('<I', 1)),
                      ('qcom,gpii', 0, struct.pack('<I', 1)),
                      ('qcom,dma-mode', 0, b'gpi\0'),
                      ('sweet,geni-i2c-abi', 0, struct.pack('<I', 1))]
        # Q5: standard ADT I2C touch slave node under se17-i2c so SweetSynapticsTCM
        # matches purely from ADT without hardcoded GPIO numbers or I2C address.
        # Platform controllers (pdc/apps-smmu/qup2-clock/gpi-dma2) are now ADT-driven
        # too, so no 20 s blind delay is needed (start-delay-s = 0).
        tcm = adt.Node()
        tcm.props = [('name', 0, b'synaptics-tcm\0'),
                     ('compatible', 0, b'syna,tcm-i2c\0'),
                     ('reg', 0, struct.pack('<I', 0x20)),
                     ('reset-gpio', 0, struct.pack('<I', 54)),
                     ('pwr-gpios', 0, struct.pack('<II', 59, 152)),
                     ('irq-gpio', 0, struct.pack('<I', 122)),
                     ('start-delay-s', 0, struct.pack('<I', 0)),
                     ('max-contacts', 0, struct.pack('<I', 10)),
                     ('sweet,tcm-abi', 0, struct.pack('<I', 1))]
        se17.children.append(tcm)
        qup2.children.append(se17)
        arm.children.append(qup2)
    if baseband:
        # B2: emit /baseband (and /arm-io/baseband) matching D22AP (iPhone10,3 / Mav17)
        # so launchd loads com.apple.CommCenter (_LimitLoadToDeviceTree=baseband),
        # MobileGestalt reports HasBaseband=true, and AppleBaseband copies config.
        # Opt-in under --baseband so ADT_DISPCC stays bit-exact.
        bb_cfg = struct.pack('<10I', 250, 500, 18500, 1000, 100, 100, 131, 37, 20, 100)
        def make_bb_node():
            bb = adt.Node()
            bb.props = [('name', 0, b'baseband\0'),
                        ('device_type', 0, b'baseband\0'),
                        ('compatible', 0, b'baseband,n41\0'),
                        ('class', 0, struct.pack('<I', 3)),
                        ('config', 0, bb_cfg)]
            return bb
        if not any(n.name == 'baseband' for n in root.children):
            root.children.append(make_bb_node())
        if not any(n.name == 'baseband' for n in arm.children):
            arm.children.append(make_bb_node())
    if ipa:
        # B3: SM8150 IPA v4.1 + GSI v2.0 node with LG G8X (mh2lm) exact regions:
        #   reg[0] ipa-reg    = 0x01E40000 / 0x7000
        #   reg[1] ipa-shared = 0x01E47000 / 0x4000 (HW reports 0x2800 = 10 KiB)
        #   reg[2] gsi        = 0x01E04000 / 0x28000 (EE=0 at +0x1C000..0x1FFFF)
        #   interrupts        = INTID 343 (SPI 311, EDGE_RISING), INTID 464 (SPI 432, LEVEL_HIGH)
        #   LG G8X carveouts  = ipa_fws 0x99900000/0x10000, ipa_gsi 0x99910000/0x5000,
        #                       imem 0x146BD000/0x2000, apps_smmu SIDs 0x520 (AP) / 0x522 (uC)
        # Opt-in under --ipa so ADT_DISPCC stays bit-exact.
        if not any(n.name == 'ipa' for n in arm.children):
            ipa_node = adt.Node()
            ipa_node.props = [
                ('name', 0, b'ipa\0'),
                ('compatible', 0, b'qcom,sm8150-ipa\0'),
                ('reg', 0, encode((
                    (0x01e40000, 0x00007000),
                    (0x01e47000, 0x00004000),
                    (0x01e04000, 0x00028000),
                ))),
                ('ipa-fw-region', 0, struct.pack('<2Q', 0x99900000, 0x00010000)),
                ('ipa-gsi-region', 0, struct.pack('<2Q', 0x99910000, 0x00005000)),
                ('ipa-imem-region', 0, struct.pack('<2Q', 0x146bd000, 0x00002000)),
                ('ipa-smmu-sids', 0, struct.pack('<2I', 0x520, 0x522)),
                ('ipa-iova-range', 0, struct.pack('<2Q', 0x20000000, 0x40000000)),
                ('sweet,ipa-abi', 0, struct.pack('<I', 1)),
            ]
            ph = gic_phandle()
            if ph:
                ipa_node.props.extend([
                    ('interrupt-parent', 0, struct.pack('<I', ph)),
                    ('interrupts', 0, struct.pack('<6I',
                                                  343, 0, 1,
                                                  464, 0, 4)),
                ])
            arm.children.append(ipa_node)
    if wlan:
        # Static /arm-io/wlan node for launchd _LimitLoadToDeviceTree=["wlan"] and
        # MobileGestalt local-mac-address lookup (replaces runtime DT synthesis).
        # Opt-in under --wlan so ADT_DISPCC stays bit-exact.
        if not any(n.name == 'wlan' for n in arm.children):
            wlan_node = adt.Node()
            wlan_node.props = [
                ('name', 0, b'wlan\0'),
                ('compatible', 0, b'qcom,wcn3990-wifi\0'),
            ]
            arm.children.append(wlan_node)
    if qupv3_0:
        # Opt-in under --qupv3-0 so ADT_DISPCC and existing ADTs stay bit-exact.
        append_qupv3_0_nodes(arm, encode, gic_phandle())
    return adt.serialize(root)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--irq-preflight', action='store_true', help='append optional F3 read-only IRQ resources')
    parser.add_argument('--display-resources', action='store_true', help='v1 expanded DISPCC, PHY/PLL and typed RPMh service (implies IRQ resources)')
    parser.add_argument('--display-noc', action='store_true', help='append sole MDSS display RSC/TCS/wrapper windows; implies display resources, requires resource2/clock1 at runtime')
    parser.add_argument('--panel-pins', action='store_true', help='append GPIO6/reset and GPIO8/TE provider; implies display resources, never authorizes reset/vendor commands')
    parser.add_argument('--panel-touch', action='store_true', help='append typed touch worker coordination service; no new GPIO/IRQ mapping, no automatic pause/resume')
    parser.add_argument('--panel-identity', action='store_true', help='reserve zeroed live-ABL panel selection slot; implies resources, never selects a revision')
    parser.add_argument('--rpmh-irq', action='store_true', help='append apps RSC GIC mapping and INTID37 completion ABI; implies display resources')
    parser.add_argument('--panel-pipeline', action='store_true', help='append LM0/PP0/CSC10 windows for mode7 pipeline rebuild; implies display NoC resources')
    parser.add_argument('--clock-provider', action='store_true', help='append the C1 clock entry; no window, no controller registration at boot')
    parser.add_argument('--clock-diag', action='store_true', help='append the C1 clock entry with the diagnostic opt-in property (implies --clock-provider)')
    parser.add_argument('--gcc', action='store_true', help='append the read-only C2 GCC backend windows and variant ABI (implies --clock-provider)')
    parser.add_argument('--dispcc', action='store_true', help='append the read-only C6-01 DISPCC backend window and variant ABI (implies --clock-provider and --display-resources; maps the page, never stores)')
    parser.add_argument('--rpmhcc', action='store_true', help='append the C4-01 read-only RPMh vote backend node (name + ARC class only, no window; implies --clock-provider and --display-resources)')
    parser.add_argument('--clock-measure', action='store_true', help='append the C2-08 measurement opt-in gate (implies --gcc); the default image stays zero-write')
    parser.add_argument('--clock-gate', action='store_true', help='append the C2-03 branch gate opt-in (implies --gcc); stores one enable bit and keeps it on until reboot')
    parser.add_argument('--clock-disable', action='store_true', help='append the C2-04 verified disable opt-in (implies --clock-gate); withdraws that enable, proves the halt and releases the demand')
    parser.add_argument('--clock-share', action='store_true', help='append the C2-05 sharing opt-in (implies --clock-gate and --clock-disable); two consumers share the gate demand and the last release retracts it')
    parser.add_argument('--clock-vote-probe', action='store_true', help='append the C2-06 read-only vote probe (implies --gcc); maps the NPU page as a fifth range and reads four CBCRs, zero stores')
    parser.add_argument('--clock-vote', action='store_true', help='append the C2-06 vote opt-in (implies --clock-vote-probe); stores one vote bit, waits for the aggregate, and withdraws it again')
    parser.add_argument('--clock-reset', action='store_true', help='append the C2-07 reset opt-in (implies --gcc); maps the NPC page for itself and pulses the NPU reset bit once, 1 us wide, only after proving the block stopped')
    parser.add_argument('--rsc-channel', action='store_true', help='append the C3-01 read-only apps RSC channel; same three ranges as the display owner, no GIC range, zero stores')
    parser.add_argument('--rsc-query', action='store_true', help='C3-02: let the channel query the read-only command DB for one known resource; requires --rsc-channel')
    parser.add_argument('--rsc-executor', action='store_true', help='C3-04: the channel becomes the sole apps executor (fourth GIC range, sweet,rsc-executor) and the display node stands down; requires --rsc-channel and --rpmh-irq')
    parser.add_argument('--rpmh-queue-selftest', action='store_true', help='C3-05: the display owner demonstrates the bounded submission queue once on this boot (sweet,rpmh-queue-selftest=1); requires --rpmh-irq')
    parser.add_argument('--rpmh-queue-cancel', action='store_true', help='C3-06: the same demonstration also takes two waiting requests back (sweet,rpmh-queue-cancel=1); requires --rpmh-queue-selftest')
    parser.add_argument('--rpmh-transaction-query', action='store_true', help='C3-07: the display owner demonstrates the per-transaction record once on this boot (sweet,rpmh-transaction-query=1); requires --rpmh-irq and implies neither queue demonstration')
    parser.add_argument('--rpmh-command-group', action='store_true', help='C3-08: the display owner asks the command-group gate for its boundary once on this boot (sweet,rpmh-command-group=1); requires --rpmh-irq, writes no register and implies nothing else')
    parser.add_argument('--display-rsc-channel', action='store_true', help='C6-11: append the read-only display RSC channel (DRV0, NOC_WINDOWS, INTID 161 described-not-armed, zero MMIO before lease); requires --display-noc')
    parser.add_argument('--display-rsc-executor', action='store_true', help='C6-13: hand display RSC/TCS/wrapper & INTID 161 execution ownership to display-rsc-channel (4th GIC range, sweet,rsc-executor=1) and set sweet,display-noc-delegated=1 on mdss; requires --display-rsc-channel and --display-noc')
    parser.add_argument('--qupv3-2', action='store_true', help='Q2/Q3: append /arm-io/qupv3-2 wrapper (0x00cc0000) and child se17-i2c (0x00c80000, 400 kHz, gpio55/56 func=1, GPII 1)')
    parser.add_argument('--baseband', action='store_true', help='B2: append /baseband and /arm-io/baseband (baseband,n41, class=3, D22AP config) for stock CommCenter')
    parser.add_argument('--ipa', action='store_true', help='B3: append /arm-io/ipa (qcom,sm8150-ipa) with LG G8X IPA v4.1 / GSI v2.0 regions, SPIs 311/432, and SMMU SIDs 0x520/0x522')
    parser.add_argument('--wlan', action='store_true', help='Standardization: append static /arm-io/wlan (qcom,wcn3990-wifi) node in ADT')
    parser.add_argument('--qupv3-0', action='store_true', help='V0/A2: append /arm-io/qup0-clock, gpi-dma0, and qupv3-0/se4-i2c (0x00890000, gpio51/52, dw7800@59, cs35l41@40/@41)')
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    source, destination = args.source, args.destination
    if source.resolve() == destination.resolve():
        sys.exit('output must differ from the baseline ADT')
    destination.write_bytes(derive(source.read_bytes(), args.irq_preflight, args.display_resources, args.display_noc, args.panel_pins, args.panel_touch, args.panel_identity, args.rpmh_irq, args.panel_pipeline, args.clock_provider, args.clock_diag, args.gcc, args.dispcc, args.clock_measure, args.clock_gate,
                      args.clock_disable, args.clock_share, args.clock_vote_probe,
                      args.clock_vote, args.clock_reset, args.rsc_channel,
                      args.rsc_query, args.rsc_executor,
                      args.rpmh_queue_selftest, args.rpmh_queue_cancel,
                      args.rpmh_transaction_query, args.rpmh_command_group,
                      args.rpmhcc, args.display_rsc_channel,
                      args.display_rsc_executor, args.qupv3_2, args.baseband, args.ipa, args.wlan, args.qupv3_0))
