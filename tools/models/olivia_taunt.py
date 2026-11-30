"""Playable Olivia's taunts (K, Nov 30): a Mixamo clip -> a MOT on her 30-bone skeleton laid out like Gene's taunts
(pl00 139 / 551: the same bones and channels) + its SEQ. olivia_player_build puts them in place of his two taunts
(resources/olivia/*.mot / *.seq; the game picks one of the two at random each time, claude/later.md "Olivia's taunts").

    python -I tools/models/olivia_taunt.py <clip.fbx> <extracted em/ema0.dat> <out.mot> <out.seq>
        --voice <sound id> --voice-frame <frame> [--tolerance 0.004] [--report <hands.txt>]

Needs Blender's Python module (pip install bpy), numpy and scipy. The retarget is the one K saw in the previews (Nov
30): each bone's world rotation relative to the clip's rest (both T-poses) carried over, her own bone lengths, the
hips' joint midpoint from the clip scaled by leg length. The legs are the clip's own through the game's leg IK: the
foot targets (20 / 24) get the clip's ankles in model space (y on Gene's convention: a planted foot's target sits
0.091 m under the ankle, 0.034 for her), their rotation the foot's in model space, the thighs' rotations as hints; the
knees are left to the IK. Keys at 30 FPS (every 2nd frame of a 60 FPS clip), no loop.
SEQ (the game's taunt reads it): bits 0x50 the whole motion and 0x20 from frame 15 (the windows the player can leave
the taunt by, as in both of Gene's), the taunt's moment (bit 0x01: the enemies' anger, the tension) at frames 50-51
as in both of his, his voice line at the frame given, footsteps (sound 70) where a foot lands, and the hand shapes
where the clip's fingers make them: 03 (index out: the L / pointing hand) and 01 (a fist), per side.
"""
import math, os, struct, sys
import numpy as np
from scipy.spatial.transform import Rotation as Rot, Slerp
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gamemodel import dat_read, scr_read, mdb_read
from mot import Mot
from npc_motion import fit_channel, write_mot

A = np.array([[1, 0, 0], [0, 0, 1], [0, -1, 0]], float)  # Blender (Z up, faces -Y) -> the game (Y up, faces +Z)
M_ = 'mixamorig:'
TARGET_DROP = 0.091     # Gene's motions: a planted foot target at y 0.044 with his ankle at 0.135
ANGER = (50, 51)        # both of Gene's taunts
CANCEL = 15             # bit 0x20 from here, as both of his
FOOTSTEP = 70           # Gene's walk / run / taunt footstep sound
# Hand shape bits (+0x3AC, func_001236E8): right 0x4000 = 1, 0x1000 = 2; left 0x8000 = 1, 0x2000 = 2.
HAND_BITS = {('R', 1): 0x4000, ('R', 3): 0x5000, ('L', 1): 0x8000, ('L', 3): 0xA000}
# Gene's taunt channels (pl00 139 / 551): rotations (x, y, z or x only), translations; bones 18 / 22 carry flag 1.
ROT3 = [1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 16, 17, 18, 20, 22, 24]
ROT1 = [9, 15, 21, 25, 26]


def dump(path):
    """Per-frame world matrices of the armature's bones and their rest (bind) world matrices, Blender space."""
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.import_scene.fbx(filepath=path, automatic_bone_orientation=False)
    arm = next(o for o in bpy.data.objects if o.type == 'ARMATURE')
    act = arm.animation_data.action
    f0, f1 = [int(round(x)) for x in act.frame_range]
    names = [b.name for b in arm.data.bones]
    bind = np.array([np.array(arm.matrix_world @ b.matrix_local) for b in arm.data.bones])
    mats = []
    for f in range(f0, f1 + 1):
        bpy.context.scene.frame_set(f)
        mats.append([np.array(arm.matrix_world @ arm.pose.bones[n].matrix) for n in names])
    return names, bind, np.array(mats), bpy.context.scene.render.fps


def her_skeleton(path):
    ents = dat_read(open(path, 'rb').read())
    raw = next(b for t, b, _ in ents if t == 'MD' and b)
    _, nodes = scr_read(raw)
    bones = mdb_read(raw, nodes[0]['mdb_off'])['bones']
    pos = []
    for i, b in enumerate(bones):
        p = b['parent']; pos.append(np.array(b['t'], float) + (pos[p] if 0 <= p < i else 0))
    return bones, np.array(pos)


def ortho(R):
    u, _, vt = np.linalg.svd(R); return u @ vt


def retarget(names, bind, mats, fps, bones, RB):
    K = {k: i for i, k in enumerate(names)}
    step = max(1, int(round(fps / 30.0)))
    frames = list(range(0, len(mats), step))
    D = lambda f, n: ortho(A @ (mats[f][K[M_ + n]][:3, :3] @ np.linalg.inv(bind[K[M_ + n]][:3, :3])) @ A.T)
    P = lambda f, n: A @ mats[f][K[M_ + n]][:3, 3]
    leg_src = bind[K[M_ + 'RightUpLeg']][2, 3] - bind[K[M_ + 'RightFoot']][2, 3]
    s = (RB[18][1] - RB[20][1]) / leg_src                     # her thigh-to-ankle height / the clip's
    ankle_src = (A @ bind[K[M_ + 'RightFoot']][:3, 3])[1] * s
    lift = RB[20][1] - ankle_src                              # the clip's rest ankle onto hers
    hip_o = (RB[18] + RB[22]) / 2
    out = []
    for f in frames:
        W = {0: np.eye(3), 17: D(f, 'Hips'), 1: D(f, 'Spine1'), 2: D(f, 'Spine2'), 3: D(f, 'Neck'), 4: D(f, 'Head'),
             5: D(f, 'RightShoulder'), 6: D(f, 'RightArm'), 7: D(f, 'RightArm'), 8: D(f, 'RightForeArm'), 10: D(f, 'RightHand'),
             11: D(f, 'LeftShoulder'), 12: D(f, 'LeftArm'), 13: D(f, 'LeftArm'), 14: D(f, 'LeftForeArm'), 16: D(f, 'LeftHand'),
             18: D(f, 'RightUpLeg'), 20: D(f, 'RightFoot'), 21: D(f, 'RightToeBase'),
             22: D(f, 'LeftUpLeg'), 24: D(f, 'LeftFoot'), 25: D(f, 'LeftToeBase')}
        W[26] = W[4]
        E = {}
        for tw, fa, ha in ((9, 8, 10), (15, 14, 16)):       # the twist bone: the forearm's half-way turn about x only
            mid = Slerp([0, 1], Rot.from_matrix([W[fa], W[ha]]))(0.5).as_matrix()
            x = Rot.from_matrix(W[fa].T @ mid).as_euler('xyz')[0]
            E[tw] = np.array([x, 0.0, 0.0]); W[tw] = W[fa] @ Rot.from_euler('x', x).as_matrix()
        for b in ROT3 + ROT1:
            if b in E:
                continue
            if b in (20, 24):
                R = W[b]                                       # the feet: model space, as the game reads them
            else:
                R = W[bones[b]['parent']].T @ W[b]
            e = Rot.from_matrix(R).as_euler('xyz')
            E[b] = np.array([e[0], 0.0, 0.0]) if b in ROT1 else e
        hm = s * (P(f, 'LeftUpLeg') + P(f, 'RightUpLeg')) / 2
        hips = hm - W[17] @ (hip_o - RB[0])
        hips[1] += lift
        ank = {20: s * P(f, 'RightFoot'), 24: s * P(f, 'LeftFoot')}
        for k in ank:
            ank[k][1] += lift
        out.append(dict(E=E, hips=hips, ank=ank))
    # her hips start over the origin (x / z): the blend from her idle doesn't slide her
    o = out[0]['hips'].copy(); o[1] = 0.0
    for fr in out:
        fr['hips'] = fr['hips'] - o
        for k in fr['ank']:
            fr['ank'][k] = fr['ank'][k] - o
    return out, frames, s


def build_mot(seq, tol):
    n = len(seq)
    recs = [(255, c, 0, ('const', 0.0)) for c in range(3)]
    for c in range(3):
        recs.append((0, c, 0, fit_channel(np.array([fr['hips'][c] for fr in seq]), False, 0.002)))
    for b in ROT3 + ROT1:
        arr = np.unwrap(np.array([fr['E'][b] for fr in seq]), axis=0)
        for c in (range(3) if b in ROT3 else range(1)):
            recs.append((b, 3 + c, 1 if b in (18, 22) else 0, fit_channel(arr[:, c], False, tol)))
    for b in (20, 24):
        for c in range(3):
            v = np.array([fr['ank'][b][c] - (TARGET_DROP if c == 1 else 0.0) for fr in seq])
            recs.append((b, c, 0, fit_channel(v, False, 0.002)))
    for b in (27, 28):
        recs += [(b, c, 0, ('const', 0.0)) for c in range(3)]
    recs.sort(key=lambda r: (r[0] if r[0] != 255 else -1, r[1]))
    return write_mot(n, 0, recs)


def touchdowns(y, up=0.03, near=0.01):
    lo = y.min(); out, air = [], False
    for f, v in enumerate(y):
        if v > lo + up: air = True
        elif air and v < lo + near: out.append(f); air = False
    return out


def hand_windows(names, mats, frames):
    """Per side, runs of frames where the clip's fingers make Gene's shape 03 (index out, the rest curled) or 01."""
    K = {k: i for i, k in enumerate(names)}
    P = lambda f, n: mats[f][K[M_ + n]][:3, 3]
    def shape(f, side):
        h = P(f, side + 'Hand'); hd = P(f, side + 'HandMiddle1') - h; hd /= np.linalg.norm(hd)
        ext = {}
        for fin in ('Index', 'Middle', 'Ring', 'Pinky'):
            d = P(f, side + 'Hand' + fin + '4') - P(f, side + 'Hand' + fin + '1'); ext[fin] = np.dot(d / np.linalg.norm(d), hd)
        curled = all(ext[x] < 0.3 for x in ('Middle', 'Ring', 'Pinky'))
        if curled and ext['Index'] > 0.8: return 3
        if curled and ext['Index'] < 0.3: return 1
        return 0
    wins = []
    for side in ('Right', 'Left'):
        sh = [shape(f, side) for f in frames]
        for k in (1, 3):                                      # fill gaps of up to 2 frames, keep runs of 3 or more
            on = np.array([x == k for x in sh])
            for i in range(1, len(on) - 2):
                if not on[i] and on[i - 1] and (on[i + 1] or on[i + 2]): on[i] = True
            i = 0
            while i < len(on):
                if on[i]:
                    j = i
                    while j + 1 < len(on) and on[j + 1]: j += 1
                    if j - i + 1 >= 3: wins.append((i, j + 1, HAND_BITS[(side[0], k)], side, k))
                    i = j + 1
                else:
                    i += 1
    return wins


def write_seq(n, sounds, attacks):
    """"SEQ\\0", (offset, count) for speed / sound / attack / effect, the files' filler word, the rows, zeros to 64."""
    hdr_end = 0x20
    snd = b''.join(struct.pack('<HH8x', f, sid) for f, sid in sounds)
    atk = b''.join(struct.pack('<HHI', a, b, p) for a, b, p in attacks)
    so = hdr_end; ao = so + len(snd); eo = ao + len(atk)
    b = struct.pack('<Q', 0x514553) + struct.pack('<8H', so, 0, so, len(sounds), ao, len(attacks), eo, 0)
    b += bytes.fromhex('0101010101efefef') + snd + atk
    return b + bytes((-len(b)) % 64)


def main(argv):
    args = argv[1:]
    opt = lambda k, d: (args.pop(args.index(k) + 1), args.remove(k))[0] if k in args else d
    tol = float(opt('--tolerance', 0.004)); voice = int(opt('--voice', -1)); vframe = int(opt('--voice-frame', 0))
    report = opt('--report', None)
    clip, ema0, out_mot, out_seq = args[:4]
    names, bind, mats, fps = dump(os.path.abspath(clip))
    bones, RB = her_skeleton(ema0)
    seq, frames, s = retarget(names, bind, mats, fps, bones, RB)
    mot = build_mot(seq, tol)
    Mot(mot)
    n = len(seq)
    steps = sorted(touchdowns(np.array([fr['ank'][20][1] for fr in seq])) + touchdowns(np.array([fr['ank'][24][1] for fr in seq])))
    sounds = ([(vframe, voice)] if voice >= 0 else []) + [(f, FOOTSTEP) for f in steps]
    wins = hand_windows(names, mats, frames)
    attacks = [(0, n, 0x50), (CANCEL, n, 0x20), (ANGER[0], ANGER[1], 0x01)] + [(a, b, bits) for a, b, bits, _, _ in wins]
    seqb = write_seq(n, sounds, attacks)
    open(out_mot, 'wb').write(mot); open(out_seq, 'wb').write(seqb)
    lines = ['%s: %d frames at 30 FPS (%d at %g), size x%.3f; %d bytes MOT, %d bytes SEQ' % (os.path.basename(clip), n, len(mats), fps, s, len(mot), len(seqb)),
             'footsteps: %s' % steps] + ['hand %s shape %02d: frames %d-%d' % (side, k, a, b) for a, b, _, side, k in wins]
    print('\n'.join(lines))
    if report:
        open(report, 'w').write('\n'.join(lines) + '\n')


if __name__ == '__main__':
    main(sys.argv)
