# The Legend of Zelda: Tears of the Kingdom (0100F2C0115B6000): the rewriter's patches of this game's own builds. dm/tools/patch_nso.py loads every profile's patches.py and applies those of a module's NSO build ID;
# CUTS, OBS and FRAME_STEP as described there ("Registered patches"). Patches of Nintendo SDK module builds are in dm/tools/sdk_patches.py
import struct
from nso_asm import ADRP, B, NOP, STP_PRE

# PEANUTS: the step by elapsed time, shared by both builds: x1 = the timing object (+0xd8 the last frame's ticks), x16 = the state page; leaves d7 = the step in seconds and d3 = 1.0
_ELAPSED_STEP = (
    0xf9406c22,   # elapsed: ldr x2,[x1,#0xd8]  last frame time in 19.2 MHz ticks
    0x9e630041,   # ucvtf d1,x2
    0x529f0003,   # mov w3,#0xf800
    0x72a02483,   # movk w3,#0x124,lsl #16 (19,200,000)
    0x1e630062,   # ucvtf d2,w3
    0x1e621821,   # fdiv d1,d1,d2          elapsed seconds
    0xb9400604,   # ldr w4,[x16,#4]        movie flag
    0x1e27d003,   # fmov s3,#30.0
    0x7100009f,   # cmp w4,#0
    0x1e201c60,   # fcsel s0,s3,s0,ne      cap = movie ? 30 : target
    0x1e22c000,   # fcvt d0,s0
    0x1e6e1003,   # fmov d3,#1.0
    0x1e601864,   # fdiv d4,d3,d0          shortest step 1 / cap
    0x1e65d005,   # fmov d5,#15.0
    0x1e651865,   # fdiv d5,d3,d5          longest step 1 / 15
    0xfd400606,   # ldr d6,[x16,#8]        lead
    0x1e663827,   # fsub d7,d1,d6
    0x1e6448e7,   # fmax d7,d7,d4
    0x1e6558e7,   # fmin d7,d7,d5          step = clamp(elapsed - lead)
    0x1e6728c6,   # fadd d6,d6,d7
    0x1e6138c6,   # fsub d6,d6,d1          lead += step - elapsed
    0x2f00e410,   # movi d16,#0
    0x1e7048c6,   # fmax d6,d6,d16
    0x1e6a1011,   # fmov d17,#0.25
    0x1e7158c6,   # fmin d6,d6,d17         lead in [0, 0.25]
    0xfd000606,   # str d6,[x16,#8]
)

# Tears of the Kingdom picks a present interval each frame (main+0x2db174: 2 = 30 fps, 3 under load) and steps its game time by 60 / fps (int fps at timing +0x50, read at main+0x2daa54
# and main+0x3e562c). The stub replaces that logic: int fps = 60 / step, and the float fps (timing +0x24, unused, per masagrator's FPSLocker config for this build, which found the
# sites) the same, which the consumers read. Android follows FPSLocker's elapsed-time path at every rate. Other hosts use it until they have a whole-vsync step.
# PEANUTS: The measured frame time is at timing frame +0xd8 (19.2 MHz
# ticks), clamped to [1 / cap, 1 / 15 s]; game time that ran ahead after a short frame (the "lead", at most 0.25 s; totk-mobile) is paid back by later frames. Prerendered movies hold 30 (the host's movie flag, state +4, hle_movie.c
# dm_movie_playing), the D-pad menu fade starts at full rate (FPSLocker's fix at main+0x1fbc80) and the swapchain argument at main+0xbe14a8 becomes 1 as in FPSLocker
def frame_step(ctx):
    here, emit, fs_site, fs_put, FS_STATE_OFF = ctx.here, ctx.emit, ctx.site, ctx.put, ctx.state
    # frame step (replaces ldrb w9,[x0,#0x58], the first instruction after the prologue)
    fs_site(0x2db18c, '09604139')
    start = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    for w in (0xbd400200,   # ldr s0,[x16]           target fps
              0x1e202008,   # fcmp s0,#0.0
              0x54000680,   # b.eq off (+52)        target 0: original path
              0xb9403e02,   # PEANUTS: ldr w2,[x16,#0x3c]   elapsed-time mode
              0x350001e2,   # cbnz w2,elapsed (+15)
              0xb9402202,   # ldr w2,[x16,#0x20]     step in vsyncs
              0x340001a2,   # cbz w2,elapsed (+13)   not decided yet: by the measured frame time
              0x1e230041,   # ucvtf s1,w2
              0x1e27d003,   # fmov s3,#30.0
              0x1e211872,   # fdiv s18,s3,s1
              0x1e322a52,   # fadd s18,s18,s18       fps = 60 / step
              0xbd002412,   # str s18,[x0,#0x24]     float fps
              0x52800785,   # mov w5,#60
              0x1ac208a5,   # udiv w5,w5,w2
              0xb9005005,   # str w5,[x0,#0x50]      integer fps
              0xf9401a04,   # ldr x4,[x16,#0x30]
              0x8b224084,   # add x4,x4,w2,uxtw
              0xf9001a04):  # str x4,[x16,#0x30]     vsyncs stepped
        emit(w)
    emit(B(here(), 0x2db284))                                       # the original epilogue
    for w in (*_ELAPSED_STEP,
              0x1e671872,   # fdiv d18,d3,d7         fps = 1 / step
              0x1e624252,   # fcvt s18,d18
              0xbd002412,   # str s18,[x0,#0x24]     float fps
              0x1e380245,   # fcvtzs w5,s18
              0xb9005005,   # str w5,[x0,#0x50]      integer fps
              0xfd400e13,   # ldr d19,[x16,#0x18]
              0x1e672a73,   # fadd d19,d19,d7
              0xfd000e13):  # str d19,[x16,#0x18]    game seconds stepped
        emit(w)
    emit(B(here(), 0x2db284))                                       # the original epilogue
    emit(0x39416009); emit(B(here(), 0x2db190))                     # off: ldrb w9,[x0,#0x58]; back
    fs_put(0x2db18c, [B(0x2db18c, start)], 'frame step by elapsed time on Android or until the host decides a whole-vsync step (0 = original interval logic)')  # PEANUTS: Install the clock hook for this build.
    # the two readers of the integer fps: float fps when on; the scvtf a few instructions later moves into the stub (s0 is not touched in between)
    for site, cvt, r in ((0x2daa54, 0x2daa6c, 19), (0x3e562c, 0x3e5638, 22)):
        fs_site(site, struct.pack('<I', 0xbd425000 | r << 5).hex()); fs_site(cvt, '00d8215e')
        start = here(); emit(STP_PRE(16, 17, 31, -16)); emit(ADRP(16, here(), FS_STATE_OFF))
        for w in (0xb9400211,                # ldr w17,[x16]
                  0x34000071,                # cbz w17,off (+12)
                  0xbd422400 | r << 5,       # ldr s0,[xR,#0x224]  float fps
                  0x14000003,                # b done (+12)
                  0xbd425000 | r << 5,       # off: ldr s0,[xR,#0x250]  integer fps
                  0x5e21d800,                # scvtf s0,s0
                  0xa8c147f0):               # done: ldp x16,x17,[sp],#16
            emit(w)
        emit(B(here(), site + 4))
        fs_put(site, [B(site, start)], 'game step reads the float fps (original integer fps and scvtf when off)')
        fs_put(cvt, [NOP], 'scvtf moved into the stub at the load')
    # D-pad menu fade (w8 is overwritten right after the site)
    fs_site(0x1fbc80, '0820201e0a04081f')
    start = here(); emit(ADRP(8, here(), FS_STATE_OFF))
    for w in (0xb9400108, 0x340001a8,       # ldr w8,[x8]; cbz w8,off (+52)
              0x1e202028, 0x54000101,       # fcmp s1,#0.0; b.ne go
              0x785fa308, 0x7100151f, 0x540000a1,   # ldurh w8,[x24,#-6]; cmp w8,#5; b.ne go
              0x785f8308, 0x7100151f, 0x54000041,   # ldurh w8,[x24,#-8]; cmp w8,#5; b.ne go
              0x1e2e1008,                   # fmov s8,#1.0
              0x1f08040a, 0x1e202008, 0x14000003,   # go: fmadd s10,s0,s8,s1; fcmp s0,#0.0; b end
              0x1e202008, 0x1f08040a):      # off: the original fcmp s0,#0.0; fmadd s10,s0,s8,s1
        emit(w)
    emit(B(here(), 0x1fbc88))
    fs_put(0x1fbc80, [B(0x1fbc80, start), NOP], 'D-pad menu fade starts at full rate under fractional steps (FPSLocker)')
    # swapchain argument (x16 is dead before the bl that follows)
    fs_site(0xbe14a8, '61a24039')
    start = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    for w in (0xb9400210, 0x34000070, 0x52800021, 0x14000002, 0x3940a261):   # ldr w16,[x16]; cbz w16,off; mov w1,#1; b end; off: ldrb w1,[x19,#0x28]
        emit(w)
    emit(B(here(), 0xbe14ac))
    fs_put(0xbe14a8, [B(0xbe14a8, start)], 'swapchain argument 1 when on (FPSLocker)')
    # Render scale (state +0x10, float written by the loader: DM_RENDER_SCALE, 1.0 by default). main+0xd5c24 sizes each view: screen size x the view's scale (5/6 for the scene: 1600x896
    # docked) x the dynamic-resolution multiplier, clamped to 8..16384 and floored to the view's alignment. The stub multiplies both extents by the factor (s6, w8 and the flags are dead
    # at main+0xd5cc0: s6 is set to 8.0 right after); any factor but 1.0 also replaces the dynamic multiplier (main+0xd5d80) with 1, so the size is fixed. 1.0 = bit-exact original
    fs_site(0xd5cc0, '08d0a8524008251e6108241e0401271e'); fs_site(0xd5d80, '062940bd')
    start = here(); emit(ADRP(8, here(), FS_STATE_OFF))
    for w in (0xbd401106,   # ldr s6,[x8,#0x10]   render scale
              0x1e250840,   # fmul s0,s2,s5       (original)
              0x1e240861,   # fmul s1,s3,s4       (original)
              0x1e2020c8,   # fcmp s6,#0.0
              0x5400006d,   # b.le skip (+12)     not set
              0x1e260800,   # fmul s0,s0,s6
              0x1e260821,   # fmul s1,s1,s6
              0x52a8d008,   # skip: mov w8,#0x46800000 (original)
              0x1e270104):  # fmov s4,w8          (original)
        emit(w)
    emit(B(here(), 0xd5cd0))
    fs_put(0xd5cc0, [B(0xd5cc0, start)], 'view render size x the host render scale (1.0 = original)'); ctx.render_scale = 1
    start = here(); emit(0xbd402906); emit(ADRP(8, here(), FS_STATE_OFF))   # ldr s6,[x8,#0x28] (original: the dynamic multiplier); x8 is dead after it
    for w in (0xbd401107,   # ldr s7,[x8,#0x10]
              0x1e2e1010,   # fmov s16,#1.0
              0x1e3020e0,   # fcmp s7,s16
              0x54000080,   # b.eq done (+16)     scale 1: the game's dynamic resolution
              0x1e2020e8,   # fcmp s7,#0.0
              0x5400004d,   # b.le done (+8)      not set
              0x1e204206):  # fmov s6,s16         a fixed scale: no dynamic multiplier
        emit(w)
    emit(B(here(), 0xd5d84))
    fs_put(0xd5d80, [B(0xd5d80, start)], 'dynamic resolution only at render scale 1.0')

# PEANUTS: Tears of the Kingdom 1.0.0 (v0). sead's interval controller (main+0x8f6bec, x0 = the controller at framework +0x248, x1 = the framework) picks 2 or 3 vsyncs a frame, keeps the
# interval at controller +0x14 and hands it on (main+0x8f6c98: framework +0x88, the window's interval, nvnWindowSetPresentInterval). Game time follows it in two places: main+0x8f68b8 stores
# interval / 2 as the engine's frame ratio (held buttons count by it) and main+0x7a83e4 makes the actors' step from it (+8 ratio = interval / 2, +0xc seconds = interval / 60). So unlike
# 1.4.3 there is no fps value: the stubs pick a fractional interval (60 x the step in seconds), leave it at state +0x2c (0 = the game's own), and both places read it there. The integer
# interval becomes 1, as framework +0x88 also drives the game's own wait (main+0xa922bc), which would hold frames for 2 vsyncs; the host paces presents. At 30 fps the fraction is 2.0, the
# shipped step. That the parts worth patching exist (D-pad fade, buffers, Ultrahand aiming) is known from masagrator's FPSLocker config for 1.2.1; it has none for 1.0.0, so the
# sites here were found in 1.0.0's code and the stubs are written for it
_STEP_OFF = 0x2c   # state page: float step in vsyncs, for this build's readers
def frame_step_100(ctx):
    here, emit, fs_site, fs_put, FS_STATE_OFF = ctx.here, ctx.emit, ctx.site, ctx.put, ctx.state
    LDR_STEP_W17 = 0xb9400211 | _STEP_OFF // 4 << 10   # ldr w17,[x16,#_STEP_OFF]
    STR_STEP_S0 = 0xbd000200 | _STEP_OFF // 4 << 10    # str s0,[x16,#_STEP_OFF]
    # the controller, right after its prologue (ldrb w9,[x0,#0x24]); x2-x5, x16, x17 and v0-v7, v16-v19 are free there
    fs_site(0x8f6c04, '09904039')
    start = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    head = [0xbd400200,   # ldr s0,[x16]           target fps
            0x1e202008,   # fcmp s0,#0.0
            None,         # b.eq off
            0xaa0103f3,   # mov x19,x1             as the original's next instructions
            0xaa0003f4,   # mov x20,x0
            0xb9403e02,   # ldr w2,[x16,#0x3c]     elapsed-time mode
            None,         # cbnz w2,elapsed
            0xb9402215,   # ldr w21,[x16,#0x20]    step in vsyncs (host)
            None,         # cbz w21,elapsed        not decided yet: by the measured frame time
            0x1e2302a0,   # ucvtf s0,w21
            STR_STEP_S0,
            0xf9401a04,   # ldr x4,[x16,#0x30]
            0x8b354084,   # add x4,x4,w21,uxtw
            0xf9001a04,   # str x4,[x16,#0x30]     vsyncs stepped
            None]         # b out
    elapsed = [*_ELAPSED_STEP,   # d7 = step in seconds
            0xd2e809c3,   # mov x3,#0x404e<<48
            0x9e670060,   # fmov d0,x3             60.0
            0x1e6008e0,   # fmul d0,d7,d0
            0x1e624000,   # fcvt s0,d0
            STR_STEP_S0,
            0xfd400e13,   # ldr d19,[x16,#0x18]
            0x1e672a73,   # fadd d19,d19,d7
            0xfd000e13,   # str d19,[x16,#0x18]    game seconds stepped
            0x52800035]   # mov w21,#1
    out = [0xb9001695, None]           # str w21,[x20,#0x14]; b main+0x8f6c98 (hands the interval on)
    off = [0xb9000000 | _STEP_OFF // 4 << 10 | 16 << 5 | 31, 0x39409009, None]   # str wzr,[x16,#_STEP_OFF]; ldrb w9,[x0,#0x24]; back
    e, o = len(head), len(head) + len(elapsed); f = o + len(out)
    head[2] = 0x54000000 | (f - 2) << 5; head[6] = 0x35000002 | (e - 6) << 5; head[8] = 0x34000015 | (e - 8) << 5; head[14] = B(14 * 4, o * 4)
    for w in head + elapsed + out[:1]: emit(w)
    emit(B(here(), 0x8f6c98))
    for w in off[:2]: emit(w)
    emit(B(here(), 0x8f6c08))
    fs_put(0x8f6c04, [B(0x8f6c04, start)], 'interval controller: a fractional step by elapsed time on Android, or the host\'s whole vsyncs (target 0 = original)')
    # the engine's frame ratio: interval x 0.5 (x16 / x17 are dead: the controller call has just returned)
    fs_site(0x8f68b8, '605e42bd'); fs_site(0x8f68cc, '00d8215e')
    start = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    for w in (LDR_STEP_W17, 0x34000071, 0x1e270220, 0x14000003,   # cbz w17,off (+3); fmov s0,w17; b done
              0xbd425e60, 0x5e21d800):                            # off: ldr s0,[x19,#0x25c]; scvtf s0,s0
        emit(w)
    emit(B(here(), 0x8f68bc))
    fs_put(0x8f68b8, [B(0x8f68b8, start)], 'frame ratio from the fractional interval (original integer and scvtf when off)')
    fs_put(0x8f68cc, [NOP], 'scvtf moved into the stub at the load')
    # the actors' step: main+0x7a83e4(step, w1 = interval), s0 = interval
    fs_site(0x7a83f4, '2000221e')
    start = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    for w in (LDR_STEP_W17, 0x34000071, 0x1e270220, 0x14000002,   # cbz w17,off (+3); fmov s0,w17; b done
              0x1e220020):                                        # off: scvtf s0,w1
        emit(w)
    emit(B(here(), 0x7a83f8))
    fs_put(0x7a83f4, [B(0x7a83f4, start)], 'actor step (ratio and seconds) from the fractional interval')
    # Layout animations (main+0x72cc68: frame +0x20 += rate +0x50 x ratio) leave frame 0 by at least a full frame, as at 30 fps: the D-pad menu's background stays black otherwise. The
    # branch after the site reads fcmp s1,#0.0
    fs_site(0x72cca0, '0828221e')
    start = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    for w in (LDR_STEP_W17, 0x340000d1,   # cbz w17,orig (+6)
              0x1e202048, 0x54000081,     # fcmp s2,#0.0; b.ne orig (+4)
              0x1e202028, 0x5400004d,     # fcmp s1,#0.0; b.le orig (+2)
              0x1e214800,                 # fmax s0,s0,s1
              0x1e222808, 0x1e202028):    # orig: fadd s8,s0,s2; fcmp s1,#0.0
        emit(w)
    emit(B(here(), 0x72cca4))
    fs_put(0x72cca0, [B(0x72cca0, start)], 'layout animations leave frame 0 at full rate under fractional steps (D-pad menu fade)')
    # window buffers: main+0x2149c70 takes w1 & 1 ? 3 : 2
    fs_site(0xe9d8b8, '61964239')
    start = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    for w in (0xb9400210, 0x34000070, 0x52800021, 0x14000002, 0x39429661):   # ldr w16,[x16]; cbz w16,off; mov w1,#1; b end; off: ldrb w1,[x19,#0xa5]
        emit(w)
    emit(B(here(), 0xe9d8bc))
    fs_put(0xe9d8b8, [B(0xe9d8b8, start)], 'three window buffers when on')
    # Ultrahand: two camera states add stick x speed (main+0x1cd3678, [x0+0xc2c]) to their pitch every frame without the step, where the other readers of that speed multiply by it
    # (+0x5c at main+0x1cd8e28, +0x74 at main+0x1cdcd8c): the speed they get is scaled by the ratio
    getter = here(); emit(ADRP(16, here(), FS_STATE_OFF))
    for w in (0xbd4c2c00, LDR_STEP_W17, 0x340000b1,   # ldr s0,[x0,#0xc2c]; cbz w17,ret (+5)
              0x1e270221, 0x1e2c1002, 0x1e220821, 0x1e210800,   # fmov s1,w17; fmov s2,#0.5; fmul s1,s1,s2; fmul s0,s0,s1
              0xd65f03c0):
        emit(w)
    for site, orig in ((0x1cd8e28, '14eaff97'), (0x1cdcd8c, '3bdaff97')):
        fs_site(site, orig); fs_put(site, [B(site, getter) | 0x80000000], 'Ultrahand pitch speed scaled by the frame step')

# 1.4.3's frame step is patches.tsv's step_* rows: a build in both files stops the rewrite (patch_nso.py load_patches)
FRAME_STEP = {'082ce09b06e33a123cb1e2770f5f9147': frame_step_100}   # PEANUTS: 1.0.0

# How general each patch is and could be (dm/tools/docs_patches.py "Binding", listed in docs/agents/game-patches.md): what, its binding now, the loosest it could have (goal),
# purpose, why; blocked or kept: why the gap stays open (cannot close yet, or left open on purpose); checked: what was checked on game files (else a judgement)
BINDING = [
    {'what': '60 fps frame step and render scale', 'now': 'build', 'goal': 'game', 'purpose': 'frame rate',
     'why': "the game's own timing object",
     'blocked': 'frame-step stubs have no function-matched form yet'},
]
