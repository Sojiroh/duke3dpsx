#!/usr/bin/env python3
"""Build DUKE.DAT (sector-aligned asset pack for the PS1 port) from DUKE3D.GRP.

Usage: mkdata.py <DUKE3D.GRP> <out dir> [--sf2 FILE.sf2]
Writes <out>/DUKE.DAT and <out>/data_index.h.  Music instruments come from the SoundFont given with
--sf2 (explicit, never searched for); without it the built-in synthesised bank is used.

Pack layout (little-endian, every entry starts on a 2048-byte sector):
  sector 0..: directory  = "DK3DPAK1", u32 count, count * ENTRY (32 bytes:
              char name[16], u32 sector, u32 size, u32 aux)
  entries:    PALS      palette blob (see write_pals)
              TABLES    raw TABLES.DAT
              TILEIDX   per-tile index, MAXTILES * TILEREC (12 bytes):
                        u16 sizx, u16 sizy, u32 picanm, u16 piece0, u8 npieces, u8 flags
                        (flags: 1 half-res copy, 2 sprite class; see build_tiles)
              PIECES    piece records (16 bytes): u16 tile, u8 w8?,... see TilePiece.pack
              TILEDATA  concatenated tile pixel data (row-major, even stride), sector aligned per piece
              PHGRP     per-level quarter-res placeholders of wall/floor tiles (see add_placeholders; index in data_index.h)
              ANIMFAM   u16 pairs (first, last): tile ranges of the short-lived effect animations (see anim_ranges)
              <maps>    E1L1.MAP ... as-is
              GAME.CON etc. as-is
              <sounds>  (added by snd pipeline) ...
"""
import os
import re
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import grp as G  # noqa: E402
import spuadpcm  # noqa: E402

SECTOR = 2048
MAXTILES = 4096
MAXPIECE = 256  # max texture page dimension in texels


def align(n, a=SECTOR):
    return (n + a - 1) & ~(a - 1)


class Pack:
    def __init__(self):
        self.entries = []  # (name, bytes, aux)

    def add(self, name, data, aux=0):
        assert len(name) <= 15, name
        self.entries.append((name.upper(), bytes(data), aux))

    def layout(self, maps):
        """Disc order of the entries (names and formats are unchanged; only the sectors differ).  A level load reads, in this
        sequence: the map, its TILEMAP_<map>, its blob of PHGRP, the SNDMAP index and the group in SNDGRP, then tiles from TILEDATA.
        So each map is followed by its TILEMAP (E1L1 last, right before PHGRP, whose first blob is E1L1's), then PHGRP, SNDMAP,
        SNDGRP and TILEDATA; everything else keeps its relative order behind them."""
        def num(m):
            mm = re.match(r"E(\d+)L(\d+)", m)
            return (int(mm.group(1)), int(mm.group(2))) if mm else (99, 0)
        order = ["PALS", "TABLES", "TILEIDX", "PIECES"]
        for m in sorted(maps, key=num, reverse=True):
            order += [m.upper(), "TILEMAP_" + m.upper()[:-4]]
        order += ["PHGRP", "SNDMAP", "SNDGRP", "TILEDATA"]
        rank = {n: i for i, n in enumerate(order)}
        assert len(rank) == len(order)
        self.entries.sort(key=lambda e: rank.get(e[0], len(order)))   # stable: the rest keeps its order

    def write(self, path):
        dirsize = align(8 + 4 + 32 * len(self.entries))
        off = dirsize
        table = []
        blobs = []
        for name, data, aux in self.entries:
            table.append((name, off // SECTOR, len(data), aux))
            blobs.append(data)
            off += align(len(data))
        with open(path, "wb") as f:
            f.write(b"DK3DPAK1")
            f.write(struct.pack("<I", len(table)))
            for name, sec, size, aux in table:
                f.write(struct.pack("<16sIII", name.encode("ascii"), sec, size, aux))
            f.write(b"\0" * (dirsize - f.tell()))
            for data in blobs:
                f.write(data)
                f.write(b"\0" * (align(len(data)) - len(data)))
        return table


class TilePiece:
    """A rectangular piece of a tile (<= MAXPIECE on each side)."""

    FMT = "<HHBBHHHI"  # tile, pad, ..  see pack()
    SIZE = 16

    def __init__(self, tile, xoff, yoff, w, h, pixels):
        self.tile, self.xoff, self.yoff, self.w, self.h = tile, xoff, yoff, w, h
        self.pixels = pixels  # row-major bytes, stride multiple of 16, rows multiple of 4
        self.sector = 0

    @property
    def stride(self):
        return max(16, (self.w + 15) & ~15)

    def pack(self):
        # u16 tile, u16 xoff, u16 yoff, u16 w, u16 h, u16 pad, u32 sector
        return struct.pack("<HHHHHHI", self.tile, self.xoff, self.yoff, self.w, self.h, 0, self.sector)


def transpose_tile(t):
    """ART tiles are column-major; return row-major numpy array (h, w)."""
    a = np.frombuffer(t.pixels, dtype=np.uint8).reshape(t.sizx, t.sizy)  # [x][y]
    return a.T  # [y][x]


def avg_color15(img, pal):
    """Average RGB of non-transparent pixels as a 15-bit PS1 color (STP set)."""
    px = img.reshape(-1)
    px = px[px != 255]
    if len(px) == 0:
        return 0x8000
    rgb = pal[px].astype(np.uint32)  # (n,3), 0..63 VGA scale
    r, g, b = (int(rgb[:, i].mean()) for i in range(3))
    return 0x8000 | ((b >> 1) << 10) | ((g >> 1) << 5) | (r >> 1)


def texture_tiles(g):
    """Tiles that only ever appear as wall/floor/ceiling textures in the shipped maps."""
    wallpics, sprpics = set(), set()
    for name in g.names(".MAP"):
        b = G.parse_map(g.read(name))
        for sec in b.sectors:
            wallpics.add(sec[6]); wallpics.add(sec[12])
        for w in b.walls:
            wallpics.add(w[6]); wallpics.add(w[7])
        for sp in b.sprites:
            sprpics.add(sp[4])
    return wallpics - sprpics


def nearest_index_table(pal):
    """5-bit RGB cube -> nearest palette index (index 255 excluded)."""
    p = pal[:255].astype(np.int32)
    r, gg, b = np.meshgrid(np.arange(32), np.arange(32), np.arange(32), indexing="ij")
    cube = np.stack([r, gg, b], -1).reshape(-1, 3) * 2 + 1  # 0..63 scale
    best = np.zeros(len(cube), dtype=np.uint8)
    for i in range(0, len(cube), 4096):
        c = cube[i : i + 4096]
        d = ((c[:, None, :] - p[None, :, :]) ** 2).sum(-1)
        best[i : i + 4096] = d.argmin(1)
    return best.reshape(32, 32, 32)


def downscale_half(img, pal, nearest):
    """2x2 box filter in RGB, re-quantised to the palette. Index 255 stays transparent."""
    h, w = img.shape
    h2, w2 = h // 2, w // 2
    a = img[: h2 * 2, : w2 * 2].reshape(h2, 2, w2, 2).transpose(0, 2, 1, 3).reshape(h2, w2, 4)
    rgb = pal[a].astype(np.int32)  # (h2,w2,4,3) 0..63
    trans = a == 255
    cnt = (~trans).sum(-1)
    rgbsum = (rgb * (~trans)[..., None]).sum(2)
    mean = rgbsum // np.maximum(cnt, 1)[..., None]
    idx = nearest[mean[..., 0] >> 1, mean[..., 1] >> 1, mean[..., 2] >> 1]
    idx[cnt < 2] = 255
    return idx.astype(np.uint8)


# PS1: tiles the game draws 1:1 on screen (rotatesprite: HUD, fonts, weapons, menus, screens), kept full resolution
# (tile numbers of names.h: 20..61 HUD icons/pickups, STATIC, 2440..2629 menus/HUD/weapons, 2813..3399 fonts/screens, 4090..4099 camera)
SPRITE_FULLRES = ((20, 61), (351, 351), (2440, 2629), (2813, 3399), (4090, 4099))


def build_tiles(tiles, pal, halfres=()):
    """Return (tileidx bytes, pieces list, tiledata bytes).
    TILEREC (16 bytes): u16 sizx, u16 sizy, s32 picanm, u16 sector (piece 0, relative to TILEDATA),
                        u16 avgcolor15, u16 npieces | flags<<8, u16 aux.
    flags bit 1: sprite-class tile (texcache.c packs it with the shelf allocator instead of a pow2 block).
    flags bit 0: a half-resolution copy exists; aux is then its sector (the runtime loads it instead of
    the full one under VRAM pressure). For multi-piece tiles (any dimension > MAXPIECE) aux is the
    first index into PIECES."""
    pieces = []
    recs = bytearray()
    data = bytearray()
    tilepix = {}  # PS1: single-piece tile -> (full-res pixels, half-res pixels or None), for the level groups
    nearest = nearest_index_table(pal) if halfres else None
    nhalf = nsprhalf = sprhalfbytes = 0
    # PS1: flags bit 1 = sprite-class tile (shelf-allocated in VRAM, never repeated as a texture): everything that is
    # not a wall/floor texture, nor an animation frame of one (frames follow/precede the tile that the map references)
    wallish = set(halfres)
    for n in halfres:
        if n in tiles:
            fr = tiles[n].picanm & 63
            wallish.update(range(max(0, n - fr), n + fr + 1))

    def add_piece(n, px, py, sub):
        h, w = sub.shape
        # PSn00bSDK LoadImage DMAs in 16-word (64-byte) chunks, so every upload must be a
        # multiple of 64 bytes: stride is a multiple of 16 texels (min 16) and the row count a
        # multiple of 4 (texcache.c piece_stride/piece_rows mirror this).
        stride = max(16, (w + 15) & ~15)
        rows = (h + 3) & ~3
        buf = np.full((rows, stride), 255, dtype=np.uint8)
        buf[:h, :w] = sub
        p = TilePiece(n, px, py, w, h, buf.tobytes())
        p.sector = len(data) // SECTOR
        assert p.sector < 65536
        data.extend(p.pixels)
        data.extend(b"\0" * (align(len(p.pixels)) - len(p.pixels)))
        return p

    for n in range(MAXTILES):
        t = tiles.get(n)
        if t is None or t.sizx <= 0 or t.sizy <= 0:
            recs += struct.pack("<HHiHHHH", 0, 0, t.picanm if t else 0, 0, 0, 0, 0)
            continue
        img = transpose_tile(t)
        tile_pieces = []
        for py in range(0, t.sizy, MAXPIECE):
            for px in range(0, t.sizx, MAXPIECE):
                tile_pieces.append(add_piece(n, px, py, img[py : py + MAXPIECE, px : px + MAXPIECE]))
        flags, aux, halfonly = 0, 0, False
        hpix = None
        if len(tile_pieces) > 1:
            aux = len(pieces)
            pieces += tile_pieces
        elif n in halfres and t.sizx >= 64 and t.sizy >= 64:
            hp = add_piece(n, 0, 0, downscale_half(img, pal, nearest))
            flags, aux = 1, hp.sector
            nhalf += 1
            hpix = hp.pixels
        elif n not in wallish and max(t.sizx, t.sizy) >= 48 and not any(a <= n <= b for a, b in SPRITE_FULLRES):
            # PS1: big world sprites (monsters, items, explosions) are always loaded at half resolution (flags 1|2)
            hp = add_piece(n, 0, 0, downscale_half(img, pal, nearest))
            flags, aux, halfonly = 1, hp.sector, True
            nsprhalf += 1
            hpix = hp.pixels
            sprhalfbytes += len(hp.pixels)
        if len(tile_pieces) == 1:
            # PS1: wall/floor-class tiles of at least 32x32 texels also get a quarter-resolution copy (the half-res
            # downscale applied twice) for the always-resident placeholders (add_placeholders)
            quarter = None
            if n in wallish and t.sizx >= PH_MIN and t.sizy >= PH_MIN:
                quarter = downscale_half(downscale_half(img, pal, nearest), pal, nearest)
            tilepix[n] = (tile_pieces[0].pixels, hpix, halfonly, quarter)
            if n not in wallish:
                flags |= 2   # sprite class: the runtime packs it with the shelf allocator (no texture window / wrapping)
        recs += struct.pack("<HHiHHHH", t.sizx, t.sizy, t.picanm, tile_pieces[0].sector,
                            avg_color15(img, pal), len(tile_pieces) | (flags << 8), aux)
    print("tiles with a half-resolution copy: %d (+%d always-half sprites, %d KB)" % (nhalf, nsprhalf, sprhalfbytes // 1024))
    return bytes(recs), pieces, data, tilepix


def load_names(path):
    """`#define NAME number` constants of the game's names.h (the group builder mirrors premap.c with them)."""
    d = {}
    for line in open(path):
        m = re.match(r"\s*#define\s+(\w+)\s+(-?\d+)\s*$", line)
        if m:
            d[m.group(1)] = int(m.group(2))
    return d


def sprite_extra_tiles(N, pn):
    """Tiles src/game/premap.c cachespritenum() would request for a sprite of picnum pn, beyond what
    the generic picnum/animation expansion covers (same table as upstream PREMAP.C cachespritenum)."""
    ex = set()
    maxc = 1
    if pn in (N["HYDRENT"], N["TOILET"], N["STALL"]):
        ex.add({N["HYDRENT"]: N["BROKEFIREHYDRENT"], N["TOILET"]: N["TOILETBROKE"], N["STALL"]: N["STALLBROKE"]}[pn])
        ex.update(range(N["TOILETWATER"], N["TOILETWATER"] + 4))
    elif pn == N["RUBBERCAN"]: maxc = 2
    elif pn == N["TOILETWATER"]: maxc = 4
    elif pn == N["FEMPIC1"]: maxc = 44
    elif pn in tuple(N[k] for k in ("LIZTROOP", "LIZTROOPRUNNING", "LIZTROOPSHOOT", "LIZTROOPJETPACK",
                                    "LIZTROOPONTOILET", "LIZTROOPDUCKING")):
        ex.update(range(N["LIZTROOP"], N["LIZTROOP"] + 72))
        ex.update(range(N["HEADJIB1"], N["LEGJIB1"] + 3))
        maxc = 0
    elif pn == N["WOODENHORSE"]:
        maxc = 5
        ex.update(range(N["HORSEONSIDE"], N["HORSEONSIDE"] + 4))
    elif pn in (N["NEWBEAST"], N["NEWBEASTSTAYPUT"]): maxc = 90
    elif pn in (N["BOSS1"], N["BOSS2"], N["BOSS3"]): maxc = 30
    elif pn in (N["OCTABRAIN"], N["OCTABRAINSTAYPUT"], N["COMMANDER"], N["COMMANDERSTAYPUT"]): maxc = 38
    elif pn == N["RECON"]: maxc = 13
    elif pn in (N["PIGCOP"], N["PIGCOPDIVE"]): maxc = 61
    elif pn == N["SHARK"]: maxc = 30
    elif pn in (N["LIZMAN"], N["LIZMANSPITTING"], N["LIZMANFEEDING"], N["LIZMANJUMP"]):
        ex.update(range(N["LIZMANHEAD1"], N["LIZMANLEG1"] + 3))
        maxc = 80
    elif pn == N["APLAYER"]: maxc = 0
    elif pn == N["ATOMICHEALTH"]: maxc = 14
    elif pn == N["DRONE"]: maxc = 10
    elif pn in (N["EXPLODINGBARREL"], N["SEENINE"], N["OOZFILTER"]): maxc = 3
    elif pn in (N["NUKEBARREL"], N["CAMERA1"]): maxc = 5
    ex.update(range(pn, pn + maxc))
    return ex


ALWAYS_RANK = -1      # HUD/font/pistol tiles: first in every level group (a new game starts with the pistol)
FAR_RANK = 1 << 20    # referenced only by sectors the portal graph cannot reach from the player start
TAIL_RANK = FAR_RANK + 1   # + index in tail_anims(): tiles every level needs at run time but no map lists
TAIL_MAX_SECTORS = 900     # per level; TILEDATA sectors are u16 (effect tiles are dropped first)
ANIMFAM_MAX = 128          # pairs texcache.c holds

# PS1: the pistol's idle/fire and reload frames (offsets from FIRSTGUN), ALWAYS_RANK
PISTOL_FRAMES = (0, 1, 2, 4, 5, 6, 8)

# PS1: first-person weapon / hand frames (player.c displayweapon() and the other rotatesprite hands) other than the
# pistol's (ALWAYS_RANK): (names.h name, offsets).  player.c requests a whole family when its weapon is selected or
# picked up (and premap.c preloads the family of the weapon held at level start), so a family must be one short seek
# away and contiguous.
FP_FAMILIES = (
    ("KNEE", range(2)), ("SHOTGUN", range(7)), ("CHAINGUN", range(7)), ("RPGGUN", range(4)),
    ("HANDTHROW", range(3)), ("HANDREMOTE", range(3)), ("SHRINKER", range(-2, 7)),   # also the expander
    ("DEVISTATOR", range(2)), ("HANDHOLDINGLASER", range(4)), ("FREEZE", (0, 2, 3, 4, 5)),
    ("FIST", range(1)), ("TIP", range(2)), ("HANDHOLDINGACCESS", range(1)), ("CRACKKNUCKLES", range(4)),
)

# PS1: sprites the game creates at run time on any level (spawn()/EGS()/shoot()/guts()/lotsof*() and the CON
# spawn/shoot/debris/guts), most common first: (names.h name, frames, transient).  frames = consecutive tiles of one
# animation (CON action, moveexplosions()/animatesprites() picnum offsets); picanm ranges are added on top.
# transient = the sprite is gone within ~2 s (these become the ANIMFAM entry).
EFFECT_ANIMS = (
    ("SHOTSPARK1", 4, True), ("SMALLSMOKE", 4, True), ("BLOOD", 4, True), ("SHELL", 2, True), ("SHOTGUNSHELL", 1, True),
    ("EXPLOSION2", 20, True), ("EXPLOSION2BOT", 20, True), ("RPG", 7, True),   # RPG: view angles
    ("JIBS1", 4, True), ("JIBS2", 4, True), ("JIBS3", 4, True), ("JIBS4", 4, True), ("JIBS5", 4, True),
    ("JIBS6", 8, True), ("HEADJIB1", 4, True), ("ARMJIB1", 4, True), ("LEGJIB1", 4, True),
    ("BLOODPOOL", 1, False), ("BULLETHOLE", 1, False), ("BLOODSPLAT1", 1, False), ("BLOODSPLAT3", 1, False),
    ("BLOODSPLAT2", 1, False), ("BLOODSPLAT4", 1, False),
    ("GLASSPIECES", 3, True), ("SCRAP6", 8, True), ("SCRAP1", 4, True), ("SCRAP2", 4, True), ("SCRAP3", 4, True),
    ("SCRAP4", 4, True), ("SCRAP5", 4, True),
    ("WATERSPLASH2", 5, True), ("WATERBUBBLE", 2, True), ("WATERDRIP", 1, False), ("WATERDRIPSPLASH", 1, False),
    ("TRANSPORTERSTAR", 6, True), ("TRANSPORTERBEAM", 4, True),
    ("FIRELASER", 1, True), ("SPIT", 1, True), ("COOLEXPLOSION1", 20, True), ("SHRINKSPARK", 4, True),
    ("GROWSPARK", 4, True), ("SHRINKEREXPLOSION", 4, True), ("FREEZEBLAST", 1, True), ("MORTER", 1, True),
    ("HEAVYHBOMB", 1, False), ("TRIPBOMB", 1, False), ("LASERLINE", 1, False),
    ("FOOTPRINTS", 1, False), ("FOOTPRINTS2", 1, False), ("FOOTPRINTS3", 1, False), ("FOOTPRINTS4", 1, False),
    # CON `spawn`: what a killed enemy drops
    ("FIRSTGUNSPRITE", 1, False), ("CHAINGUNSPRITE", 1, False), ("SHOTGUNSPRITE", 1, False), ("AMMO", 1, False),
    ("BATTERYAMMO", 1, False), ("SHOTGUNAMMO", 1, False), ("SHIELD", 1, False), ("ATOMICHEALTH", 14, False),
    ("BURNING", 14, True), ("BURNING2", 14, True),   # FIRE / FIRE2 are the same art
    ("FORCERIPPLE", 8, True), ("MONEY", 1, False), ("MAIL", 1, False), ("PAPER", 1, False), ("FECES", 1, False),
    ("STEAM", 5, False), ("LIZMANHEAD1", 4, True), ("LIZMANARM1", 4, True), ("LIZMANLEG1", 4, True),
    ("DUKETORSO", 8, True), ("DUKEGUN", 8, True), ("DUKELEG", 8, True),
)


def tail_anims(tiles, tilepix, N):
    """[(transient, sorted tiles)]: FP_FAMILIES, then EFFECT_ANIMS; a list index is the TAIL_RANK offset.  Only
    single-piece tiles that exist (the keys of tilepix) are listed."""
    out = [(False, sorted(N[name] + k for k in offs if N[name] + k in tilepix)) for name, offs in FP_FAMILIES]
    for name, frames, transient in EFFECT_ANIMS:
        if name not in N:
            continue
        anim = set(range(N[name], N[name] + frames))
        for t in list(anim):
            tl = tiles.get(t)
            if tl is not None and tl.picanm & 63:
                f = tl.picanm & 63
                anim.update(range(t - f, t + 1) if (tl.picanm >> 6) & 3 == 3 else range(t, t + f + 1))
        out.append((transient, sorted(t for t in anim if t in tilepix)))
    return out


def anim_ranges(anims):
    """ANIMFAM pairs: the runs of at least two consecutive tiles of every transient animation."""
    pairs = []
    for transient, ts in anims:
        if not transient:
            continue
        i = 0
        while i < len(ts):
            j = i
            while j + 1 < len(ts) and ts[j + 1] == ts[j] + 1:
                j += 1
            if j > i:
                pairs.append((ts[i], ts[j]))
            i = j + 1
    pairs.sort()
    assert len(pairs) <= ANIMFAM_MAX, len(pairs)
    assert all(a[1] < b[0] for a, b in zip(pairs, pairs[1:])), "ANIMFAM ranges overlap"
    return pairs


def sector_hops(board, N):
    """Hop count from the player's start sector to every sector: one hop per wall nextsector link, plus one per
    teleporter jump (two sector effector sprites with lotag 7 and the same hitag; E1L1 starts in a closed room
    that only a teleporter leaves). Sectors the walk never reaches are absent."""
    ns = len(board.sectors)
    adj = {}
    tele = {}
    for sp in board.sprites:   # sprite: [4] picnum, [13] sectnum, [20] lotag, [21] hitag
        if sp[4] == N["SECTOREFFECTOR"] and sp[20] == 7 and 0 <= sp[13] < ns:
            tele.setdefault(sp[21], set()).add(sp[13])
    for sects in tele.values():
        for a in sects:
            adj.setdefault(a, set()).update(sects - {a})
    hop = {board.cursectnum: 0} if 0 <= board.cursectnum < ns else {}
    todo = list(hop)
    for s in todo:
        sec = board.sectors[s]
        for n in [w[4] for w in board.walls[sec[0] : sec[0] + sec[1]]] + sorted(adj.get(s, ())):
            if 0 <= n < ns and n not in hop:
                hop[n] = hop[s] + 1
                todo.append(n)
    return hop


def level_tile_ranks(board, tiles, N, anims):
    """Single source of truth for a level's group: {tile: rank} for every tile the level can ask for (map
    picnums, their picanm animation ranges, cachespritenum() extras, tiles cachegoodsprites() loads each
    level, and the first-person / run-time effect tiles of tail_anims()). rank = fewest portal/teleporter hops from
    the player start to a sector using the tile (walls, overwalls, floor, ceiling, sprites); animation frames and
    cachespritenum() extras take the rank of their base tile; the always-needed tiles get ALWAYS_RANK, tiles only
    used by unreachable sectors FAR_RANK.  A tail_anims() tile the map does not already rank gets TAIL_RANK + the
    index of its animation, so each family/animation is one run at the end of the group."""
    hop = sector_hops(board, N)
    base = {}

    def use(t, r):
        if r < base.get(t, FAR_RANK + 1):
            base[t] = r

    for si, s in enumerate(board.sectors):
        r = hop.get(si, FAR_RANK)
        use(s[6], r); use(s[12], r)
        if s[6] == N["LA"] or s[12] == N["LA"]:
            use(N["LA"] + 1, r); use(N["LA"] + 2, r)
        for w in board.walls[s[0] : s[0] + s[1]]:
            use(w[6], r); use(w[7], r)
    for sp in board.sprites:
        r = hop.get(sp[13], FAR_RANK)
        use(sp[4], r)
        for t in sprite_extra_tiles(N, sp[4]):
            use(t, r)
    # the pistol's idle/fire frames and the reload frames a new game starts with (player.c weapfam[]; premap.c
    # cachegoodsprites() preloads the family of the weapon in hand, the other families are in the group's tail)
    for t in [N["BOTTOMSTATUSBAR"], *range(N["STARTALPHANUM"], N["ENDALPHANUM"] + 1),
              *(N["FIRSTGUN"] + k for k in PISTOL_FRAMES)]:
        base[t] = ALWAYS_RANK
    out = {}
    for t, r in base.items():
        out[t] = min(r, out.get(t, r))
        tl = tiles.get(t)
        if tl is None:
            continue
        frames, typ = tl.picanm & 63, (tl.picanm >> 6) & 3
        if frames:
            for f in (range(t - frames, t + 1) if typ == 3 else range(t, t + frames + 1)):
                out[f] = min(r, out.get(f, r))
    for i, (_, ts) in enumerate(anims):
        for t in ts:
            out.setdefault(t, TAIL_RANK + i)
    return out


def build_groups(g, tiles, tilepix, data, pack, N, anims):
    """Append per-level tile groups to the TILEDATA blob `data` (a bytearray) and add a TILEMAP_<MAP> entry
    for each map: records (u16 tile, u16 sector, u16 halfsector), sorted by tile, sectors relative to TILEDATA
    (so texcache needs no change). Disc order: full-res pieces first, then the half-res copies, each ordered
    by level_tile_ranks() (always-needed tiles, then by portal distance from the player start, then
    unreachable ones; ties by tile number), so the preload and the streaming read the nearest tiles first.
    The tail of each part is the tail_anims() tiles the map does not rank itself: the first-person weapon/hand
    families, then the run-time effect animations, each one contiguous; effect tiles are dropped from the end
    if the tail would exceed TAIL_MAX_SECTORS.
    Multi-piece tiles stay global. Returns ({map: (first sector, sector count)}, {map: [wall/floor tiles of the level
    that have a quarter-res copy]})."""
    groups, phlists = {}, {}
    added, dropped = [], 0

    def sectors(t):
        full, half, halfonly, _ = tilepix[t]
        if halfonly:
            return align(len(half)) // SECTOR
        return (align(len(full)) + (align(len(half)) if half is not None else 0)) // SECTOR

    for name in g.names(".MAP"):
        board = G.parse_map(g.read(name))
        rank = level_tile_ranks(board, tiles, N, anims)
        ts = sorted((t for t in rank if t in tilepix), key=lambda t: (rank[t], t))   # nearest first, ties by tile number
        cost = sum(sectors(t) for t in ts if rank[t] >= TAIL_RANK)
        while cost > TAIL_MAX_SECTORS:
            assert rank[ts[-1]] >= TAIL_RANK + len(FP_FAMILIES), "first-person tiles exceed TAIL_MAX_SECTORS"
            cost -= sectors(ts.pop())
            dropped += 1
        added.append(cost)
        first = len(data) // SECTOR
        sect, half = {}, {}
        for t in ts:
            if tilepix[t][2]:   # PS1: always-half sprite: the half copy takes the full-res slot of the group (full-res is never read)
                sect[t] = half[t] = len(data) // SECTOR
                data.extend(tilepix[t][1]); data.extend(b"\0" * (align(len(data)) - len(data)))
                continue
            sect[t] = len(data) // SECTOR
            data.extend(tilepix[t][0]); data.extend(b"\0" * (align(len(data)) - len(data)))
        for t in ts:
            if tilepix[t][1] is not None and not tilepix[t][2]:
                half[t] = len(data) // SECTOR
                data.extend(tilepix[t][1]); data.extend(b"\0" * (align(len(data)) - len(data)))
        assert len(data) // SECTOR < 65536, "TILEDATA with groups exceeds u16 sectors"
        recs = b"".join(struct.pack("<HHH", t, sect[t], half.get(t, 0)) for t in sorted(ts))
        mname = name[:-4]
        pack.add("TILEMAP_" + mname, recs)
        groups[mname] = (first, len(data) // SECTOR - first)
        phlists[mname] = [t for t in sorted(ts) if tilepix[t][3] is not None and rank[t] < TAIL_RANK]   # the map's own walls only
    print("level groups: +%d sectors per level for first-person/effect tiles (max %d)%s" %
          (sum(added) // len(added), max(added), "; %d effect tiles dropped over all levels" % dropped if dropped else ""))
    return groups, phlists


PH_MIN = 32   # smallest tile (both dimensions) that gets a placeholder


def ph_block(w, h):
    """Pow2 VRAM block (texels) texcache.c gives a w x h upload (stride multiple of 16, rows multiple of 4)."""
    bw = 8
    while bw < max(16, (w + 15) & ~15):
        bw <<= 1
    bh = 8
    while bh < ((h + 3) & ~3):
        bh <<= 1
    return bw * bh


def add_placeholders(pack, tilepix, phlists):
    """PS1: PHGRP, the always-resident quarter-resolution placeholders of wall/floor tiles.  texcache.c reads a
    level's blob in one CD command at level start and uploads every tile as a locked VRAM block, so a wall whose
    real tile is still streaming in is drawn blurry instead of as a flat colour.
    The index (map name -> first sector in PHGRP, sector count, record count) is not a second pack entry: it goes
    into data_index.h as the DAT_PH_MAPS X-macro (returned here as a list), so the level start needs one CD command
    instead of two (each costs ~10 vsyncs).  A level blob starts on a sector boundary: nrec records { u16 tile; u8 w; u8 h;
    u32 byte offset of the pixels in the blob }, padded to 64 bytes, then the pixel rows (stride = w rounded up to 16,
    rows rounded up to 4, i.e. the upload layout of the real tiles).  Records are ordered by decreasing VRAM block
    size (the runtime allocates in that order: big blocks first fragment the buddy pages least)."""
    grp, table = bytearray(), []
    tot = [0, 0, 0, 0]
    print("placeholders (quarter-res wall/floor tiles >= %d px):" % PH_MIN)
    for mname in sorted(phlists):
        ts = phlists[mname]
        items = []
        for t in ts:
            q = tilepix[t][3]
            h, w = q.shape
            assert w < 256 and h < 256
            items.append((-ph_block(w, h), t, w, h, q))
        items.sort(key=lambda it: (it[0], it[1]))
        assert len(items) <= 254, (mname, len(items))   # texcache.c: u8 tile index
        recs, pix = bytearray(), bytearray()
        base = (8 * len(items) + 63) & ~63
        texels = blocks = 0
        for nb, t, w, h, q in items:
            stride, rows = max(16, (w + 15) & ~15), (h + 3) & ~3
            buf = np.full((rows, stride), 255, dtype=np.uint8)
            buf[:h, :w] = q
            recs += struct.pack("<HBBI", t, w, h, base + len(pix))
            pix += buf.tobytes()
            texels += w * h
            blocks += -nb
        blob = bytes(recs) + b"\0" * (base - len(recs)) + bytes(pix)
        assert len(blob) <= 65536, (mname, len(blob))   # the 64 KB staging buffer
        first = len(grp) // SECTOR
        grp += blob + b"\0" * (align(len(blob)) - len(blob))
        table.append((mname, first, align(len(blob)) // SECTOR, len(items)))
        print("  %-5s %3d tiles %6d texels %6d block texels (%.1f%% of cache) %6d bytes" %
              (mname, len(items), texels, blocks, blocks * 100.0 / (768 * 512 * 2), len(blob)))
        for i, v in enumerate((len(items), texels, blocks, len(blob))):
            tot[i] += v
    assert all(len(m) < 8 and first < 65536 and nsect <= 32 for m, first, nsect, _ in table)
    pack.add("PHGRP", grp)
    print("placeholders: %d maps, %d tiles, %d texels, %d block texels, %d bytes (disc growth %d KB, 1 pack entry)" %
          (len(phlists), tot[0], tot[1], tot[2], tot[3], align(len(grp)) // 1024))
    return table


def write_pals(g):
    """PALS blob: u8 numlookups; 768 base palette; numlookups*(1 + 256) lookups (palnum byte then remap);
    then 5 * 768 extra base palettes (water, slime, title, drealms, ending); then 32 shade->brightness bytes."""
    palette = g.read("PALETTE.DAT")
    base = palette[:768]
    numpalookups = struct.unpack("<h", palette[768:770])[0]
    shade = palette[770 : 770 + numpalookups * 256]
    lookup = g.read("LOOKUP.DAT")
    numl = lookup[0]
    p = 1
    out = bytearray()
    out.append(numl)
    out += base
    for _ in range(numl):
        out.append(lookup[p])
        out += lookup[p + 1 : p + 257]
        p += 257
    for _ in range(5):
        out += lookup[p : p + 768]
        p += 768
    # shade -> brightness: mean luminance ratio of remapped colours vs originals
    pal = np.frombuffer(base, dtype=np.uint8).reshape(256, 3).astype(np.float64)
    lum = pal @ np.array([0.299, 0.587, 0.114])
    bright = []
    for s in range(32):
        if s < numpalookups:
            tbl = np.frombuffer(shade[s * 256 : (s + 1) * 256], dtype=np.uint8)
            mask = lum > 4
            ratio = (lum[tbl[mask]] / lum[mask]).mean()
        else:
            ratio = 0.0
        bright.append(max(0, min(128, int(round(ratio * 128)))))
    out += bytes(bright)
    return bytes(out), numl, bright


# ---------------------------------------------------------------------------------------------
# Sound / music (audio port).  Sound entries keep the original .VOC names; the data is
# SPU-ADPCM (tools/spuadpcm.py): (nblocks audio + 1 silent terminator block flagged 0x01), 16 bytes
# per block, aux = native sample rate in Hz.  The runtime (src/ps1/spu_fx.c) patches the loop flags
# in the staging buffer when a sound is played looped.  Music: tools/mkmusic.py (MUSBANK + songs).
# ---------------------------------------------------------------------------------------------
def voc_to_pcm(data):
    """Parse a Creative VOC file; return (rate, int16 mono numpy array)."""
    if not data.startswith(b"Creative Voice File"):
        raise ValueError("not a VOC file")
    p = struct.unpack("<H", data[20:22])[0]
    rate = None
    chunks = []
    bits = 8
    while p < len(data):
        t = data[p]
        if t == 0:
            break
        size = int.from_bytes(data[p + 1 : p + 4], "little")
        body = data[p + 4 : p + 4 + size]
        if t == 1:  # sound data: freq divisor, codec, 8-bit unsigned PCM
            if rate is None:
                rate = 1000000 // (256 - body[0])
                bits = 8
            chunks.append(body[2:])
        elif t == 2:  # continuation
            chunks.append(body)
        elif t == 9:  # new format: u32 rate, u8 bits, u8 channels, u16 codec, 4 reserved
            if rate is None:
                rate = struct.unpack("<I", body[:4])[0]
                bits = body[4] or 8
            chunks.append(body[12:])
        p += 4 + size
    raw = b"".join(chunks)
    if rate is None:
        rate = 8000
    if bits == 16:
        pcm = np.frombuffer(raw[: len(raw) & ~1], dtype="<i2").astype(np.int32)
    else:
        pcm = (np.frombuffer(raw, dtype=np.uint8).astype(np.int32) - 128) << 8
    return rate, pcm


def looped_voc_names(g):
    """Names (upper-case) of VOCs that some definesound marks as looping (type bit 0)."""
    names = set()
    for cname in ("USER.CON", "GAME.CON", "DEFS.CON"):
        if cname not in g.entries:
            continue
        txt = g.read(cname).decode("latin1")
        for m in re.finditer(r"^\s*definesound\s+\w+\s+(\S+)\s+-?\d+\s+-?\d+\s+-?\d+\s+(-?\d+)", txt, re.M):
            if int(m.group(2)) & 1:
                names.add(m.group(1).upper())
    return names


def add_sounds(g, pack):
    looped = looped_voc_names(g)
    raw_total = adpcm_total = 0
    sq_err = sq_sig = 0.0
    nsnd = 0
    worst = (0.0, "")
    biggest = (0, "")
    blobs = {}
    for name in g.names(".VOC"):
        rate, pcm = voc_to_pcm(g.read(name))
        if len(pcm) == 0:
            pcm = np.zeros(28, dtype=np.int32)
        pcm = pcm.copy()
        if name in looped:
            # PS1: pad to a whole ADPCM block by stretching the cycle, not with zeros (a zero gap
            # would click on every loop; spu_fx.c loops block 0 .. last audio block)
            pcm = spuadpcm.pad_loop(pcm)
        else:
            # short fade-out so the terminator block (silence) does not click
            n = min(len(pcm) // 4, max(8, int(rate * 0.006)))
            if n > 0:
                pcm[-n:] = (pcm[-n:] * np.linspace(1.0, 0.0, n)).astype(np.int32)
        blob = spuadpcm.encode(pcm, restart=name in looped)
        dec = spuadpcm.decode(blob)
        n = len(pcm)
        err = spuadpcm.rms_error(pcm, dec)
        sig = float(np.sqrt((pcm.astype(np.float64) ** 2).mean())) or 1.0
        sq_err += err * err * n
        sq_sig += sig * sig * n
        if err / sig > worst[0] and sig > 200:
            worst = (err / sig, name)
        raw_total += n
        adpcm_total += len(blob)
        nsnd += 1
        if len(blob) > biggest[0]:
            biggest = (len(blob), name)
        pack.add(name, blob, rate)
        blobs[name] = blob
    snr = 10 * np.log10(sq_sig / max(sq_err, 1e-9))
    print("sounds: %d VOC -> SPU-ADPCM, %.2f MB PCM samples -> %.2f MB ADPCM; round-trip RMS err %.1f LSB (SNR %.1f dB, worst %s rel %.2f); largest %s %d KB; looping %d"
          % (nsnd, raw_total / 1e6, adpcm_total / 1e6, np.sqrt(sq_err / max(raw_total, 1)), snr, worst[1], worst[0],
             biggest[1], biggest[0] // 1024, len(looped)))
    return blobs


def con_sound_tables(g):
    """PS1: what the CON scripts say about sounds.  Returns (defs, sounds, actor_sounds): defs = {label: number}
    of every `define`; sounds = {number: (VOC name, definesound flags)}; actor_sounds = {tile: set of sound numbers}
    that actor `tile` can play: the `sound` / `globalsound` / `soundonce` labels of its `actor` / `useractor` block
    and, transitively, of every `state` it calls and every actor it clones (`cactor`) or creates (`spawn` / `shoot` /
    `eshoot`).  `ifsound` / `stopsound` are not collected (they never need the sample)."""
    txt = ""
    for cname in ("DEFS.CON", "USER.CON", "GAME.CON"):
        if cname in g.entries:
            t = g.read(cname).decode("latin1")
            t = re.sub(r"/\*.*?\*/", " ", t, flags=re.S)
            txt += re.sub(r"//[^\n]*", " ", t) + "\n"
    defs = {m.group(1): int(m.group(2)) for m in re.finditer(r"^\s*define\s+(\w+)\s+(-?\d+)", txt, re.M)}
    sounds = {}
    for m in re.finditer(r"^\s*definesound\s+(\w+)\s+(\S+)\s+-?\d+\s+-?\d+\s+-?\d+\s+(-?\d+)", txt, re.M):
        if m.group(1) in defs:
            sounds[defs[m.group(1)]] = (m.group(2).upper(), int(m.group(3)))

    def val(tok):
        return int(tok) if re.fullmatch(r"-?\d+", tok) else defs.get(tok)

    tok = re.findall(r"[^\s{}]+", txt)
    states, actors = {}, {}   # name / tile -> [sound numbers, called states, referenced tiles]
    body = None
    i = 0
    while i < len(tok):
        t = tok[i]
        if body is None:
            if t == "state" and i + 1 < len(tok):
                body = states.setdefault(tok[i + 1], [set(), set(), set()])
                i += 2
                continue
            if t in ("actor", "useractor") and i + 2 < len(tok):
                tile = val(tok[i + 1 if t == "actor" else i + 2])
                body = actors.setdefault(tile, [set(), set(), set()])
                i += 2
                continue
        else:
            if t in ("ends", "enda"):
                body = None
            elif t in ("sound", "globalsound", "soundonce") and i + 1 < len(tok):
                n = val(tok[i + 1])
                if n in sounds:
                    body[0].add(n)
            elif t == "state" and i + 1 < len(tok):
                body[1].add(tok[i + 1])
            elif t in ("spawn", "shoot", "eshoot", "cactor") and i + 1 < len(tok):
                body[2].add(val(tok[i + 1]))
        i += 1

    actor_sounds = {}
    for tile in actors:
        snd, seen_s, seen_a, todo = set(), set(), set(), [("a", tile)]
        while todo:
            kind, key = todo.pop()
            seen, table = (seen_a, actors) if kind == "a" else (seen_s, states)
            if key in seen or key not in table:
                continue
            seen.add(key)
            snd |= table[key][0]
            todo += [("s", s) for s in table[key][1]] + [("a", a) for a in table[key][2]]
        actor_sounds[tile] = snd
    return defs, sounds, actor_sounds


def c_sound_names(path, names):
    """Sound numbers named by constant in the spritesound/xyzsound/sound/stopsound calls of a game C file."""
    src = re.sub(r"/\*.*?\*/", " ", open(path, errors="replace").read(), flags=re.S)
    return {names[m] for m in re.findall(r"\b(?:spritesound|xyzsound|sound|stopsound)\(\s*([A-Z][A-Z_0-9]+)", src) if m in names}


def recog_sounds(path, names, N):
    """{tile: sound numbers} of game.c check_fta_sounds(): the sound an enemy plays when it first sees the player."""
    src = open(path, errors="replace").read()
    m = re.search(r"void check_fta_sounds\(short i\)\s*\{(.*?)\n\}", src, re.S)
    out, cases, reset = {}, [], False
    for line in (m.group(1).splitlines() if m else []):
        c = re.match(r"\s*case\s+(\w+)\s*:", line)
        if c:
            if reset:
                cases, reset = [], False
            cases.append(N.get(c.group(1)))
        for s in re.findall(r"\b(?:spritesound|sound)\(\s*([A-Z][A-Z_0-9]+)", line):
            if s in names:
                for t in cases:
                    out.setdefault(t, set()).add(names[s])
        if re.search(r"\bbreak\s*;", line):
            reset = True
    return out


def add_sound_group(g, pack, blobs):
    """PS1: per-level sound preload groups.  precachenecessarysounds() preloads a group before the level starts
    (and nothing else is loaded synchronously during play: sounds.c queues the rest asynchronously).  Per map the
    group lists, until 75% of the SPU sample cache (spu_priv.h SPU_FX_BASE..LIMIT) is used, the sounds the level
    can play, most important first (within a tier smaller samples first, so more sounds fit):
      0. src/game/player.c (weapons, movement, pickups, ...; constant names in its sound calls), plus the
         E1L1 menu sounds that getsound() always loads there;
      1. map actors: for every sprite picnum of the map, its CON actor block + called states (con_sound_tables),
         and the check_fta_sounds() recognition sound of game.c for that picnum;
      2. ambience: MUSICANDSFX sprites' lotag (and lotag..lotag+hitag for definesound flag 16) of the map;
      3. generic: the APLAYER actor block (pain/death/jibs), src/game/sector.c and actors.c constants;
    then the remaining sounds in number order (the old behaviour).  "*" is the group for any other map
    (tiers 0 and 3 + filler).  SNDGRP = all groups back to back (each starts on a sector boundary, blobs 16-byte
    aligned, same bytes as the global copies); SNDMAP (aux = map count) = table { char name[16]; u32 first record;
    u32 record count } per map, then the records { u16 soundnum, u16 0, u32 byte offset in SNDGRP, u32 size }."""
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "game")
    N = load_names(os.path.join(root, "names.h"))
    snames = load_names(os.path.join(root, "soundefs.h"))
    defs, sounds, actor_sounds = con_sound_tables(g)
    avail = {n for n, (voc, _) in sounds.items() if voc in blobs}
    size = {n: (len(blobs[sounds[n][0]]) + 63) & ~63 for n in avail}
    budget = (0x7D940 - 0x2A000) // 4 * 3   # spu_priv.h SPU_FX_BASE..SPU_FX_LIMIT, sounds.c: 3/4 of the cache
    special = (17, 99, 189, 232, 233)       # getsound(): always preloaded on E1L1 (beyond the budget)
    maxrec = 192                            # sounds.c SNDGRP_MAXREC
    c_player = c_sound_names(os.path.join(root, "player.c"), snames) & avail
    c_generic = (c_sound_names(os.path.join(root, "sector.c"), snames) |
                 c_sound_names(os.path.join(root, "actors.c"), snames)) & avail
    c_generic |= actor_sounds.get(N["APLAYER"], set()) & avail
    recog = recog_sounds(os.path.join(root, "game.c"), snames, N)

    def make_group(mapname, board):
        tiers = [set(c_player)]
        if mapname == "E1L1.MAP":
            tiers[0] |= set(special) & avail
        act, amb = set(), set()
        if board is not None:
            for tile in {sp[4] for sp in board.sprites}:
                act |= actor_sounds.get(tile, set()) | recog.get(tile, set())
            for sp in board.sprites:
                if sp[4] == N["MUSICANDSFX"] and sp[20] < 999:
                    rng = range(sp[20], sp[20] + sp[21] + 1) if sp[20] in sounds and sounds[sp[20]][1] & 16 else (sp[20],)
                    amb.update(rng)
        tiers += [act & avail, amb & avail, set(c_generic)]
        chosen, used = [], 0
        for tier in tiers:
            for n in sorted(tier, key=lambda n: (size[n], n)):
                if n not in chosen and used + size[n] <= budget and len(chosen) < maxrec - len(special):
                    chosen.append(n)
                    used += size[n]
        for n in sorted(avail):   # filler, number order
            if n not in chosen and used + size[n] <= budget and len(chosen) < maxrec - len(special):
                chosen.append(n)
                used += size[n]
        if mapname == "E1L1.MAP":
            chosen += [n for n in special if n in avail and n not in chosen]
        return chosen, used

    groups = [(name, G.parse_map(g.read(name))) for name in g.names(".MAP")] + [("*", None)]
    assert len(groups) * 24 <= maxrec * 12, len(groups)
    grp, table, recs = bytearray(), bytearray(), bytearray()
    nrec = 0
    fits = []
    for mapname, board in groups:
        chosen, used = make_group(mapname, board)
        grp.extend(b"\0" * (align(len(grp)) - len(grp)))
        first = nrec
        for n in chosen:
            blob = blobs[sounds[n][0]]
            assert len(blob) % 16 == 0
            recs += struct.pack("<HHII", n, 0, len(grp), len(blob))
            grp += blob
            nrec += 1
        table += struct.pack("<16sII", mapname.encode(), first, len(chosen))
        fits.append((mapname, len(chosen), used // 1024))
    pack.add("SNDGRP", grp)
    pack.add("SNDMAP", bytes(table) + bytes(recs), len(groups))
    print("sound groups: %d maps, %.1f MB; sounds per group %d..%d, %s KB used of %d KB" %
          (len(groups), len(grp) / 1e6, min(f[1] for f in fits), max(f[1] for f in fits),
           "/".join(str(f[2]) for f in fits[:1] + fits[-1:]), budget // 1024))


def add_music(g, pack, sf2=None):
    import mkmusic  # tools/mkmusic.py: MUSBANK + per-song event streams

    mkmusic.add_music(g, pack, sf2=sf2)


def main():
    argv = sys.argv[1:]
    sf2 = None
    if "--sf2" in argv:  # PS1: explicit SoundFont for the music bank; never auto-detected
        i = argv.index("--sf2")
        sf2 = argv[i + 1] or None
        del argv[i:i + 2]
    grp_path, outdir = argv[0], argv[1]
    os.makedirs(outdir, exist_ok=True)
    g = G.Grp(grp_path)
    pack = Pack()

    pals, numl, bright = write_pals(g)
    pack.add("PALS", pals, numl)
    pack.add("TABLES", g.read("TABLES.DAT"))

    tiles = G.load_all_tiles(g, MAXTILES)
    pal = np.frombuffer(g.read("PALETTE.DAT")[:768], dtype=np.uint8).reshape(256, 3)
    tileidx, pieces, tiledata, tilepix = build_tiles(tiles, pal, texture_tiles(g))
    pack.add("TILEIDX", tileidx, MAXTILES)
    pack.add("PIECES", b"".join(p.pack() for p in pieces), len(pieces))
    gsize = len(tiledata)
    # PS1: the level groups are appended to the TILEDATA blob (their sectors are relative to TILEDATA)
    N = load_names(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "game", "names.h"))
    anims = tail_anims(tiles, tilepix, N)
    groups, phlists = build_groups(g, tiles, tilepix, tiledata, pack, N, anims)
    phmap = add_placeholders(pack, tilepix, phlists)   # next to the TILEMAP_* entries (read just before it) and ahead of TILEDATA: a short seek
    pack.add("TILEDATA", tiledata)
    print("tile groups: %d maps, %.1f MB (global TILEDATA %.1f MB)" % (len(groups), (len(tiledata) - gsize) / 1e6, gsize / 1e6))

    for name in g.names(".MAP"):
        pack.add(name, g.read(name))
    for name in ("GAME.CON", "USER.CON", "DEFS.CON", "LOOKUP.DAT"):
        pack.add(name, g.read(name))
    # PS1: tile ranges of the short-lived effect animations (texcache.c queues the frames of a range together)
    ranges = anim_ranges(anims)
    pack.add("ANIMFAM", b"".join(struct.pack("<HH", a, b) for a, b in ranges))
    print("ANIMFAM: %d effect animation ranges" % len(ranges))
    for name in g.names(".ANM"):
        pack.add(name, g.read(name))
    add_music(g, pack, sf2)
    add_sound_group(g, pack, add_sounds(g, pack))
    pack.layout([m for m in g.names(".MAP")])
    pack.add("DUKE3D.BIN", g.read("DUKE3D.BIN"))

    table = pack.write(os.path.join(outdir, "DUKE.DAT"))

    with open(os.path.join(outdir, "data_index.h"), "w") as h:
        h.write("/* generated by mkdata.py - do not edit */\n#pragma once\n")
        h.write("#define DAT_MAXTILES %d\n#define DAT_NUMLOOKUPS %d\n#define DAT_NUMPIECES %d\n" % (MAXTILES, numl, len(pieces)))
        for name, sec, size, aux in table:
            ident = re.sub(r"[^A-Z0-9_]", "_", name)
            h.write("#define DAT_%s_SECTOR %d\n#define DAT_%s_SIZE %d\n" % (ident, sec, ident, size))
        h.write("/* placeholder index (texcache.c): X(map name, first sector in PHGRP, sector count, record count) */\n#define DAT_PH_MAPS \\\n")
        for mname, first, nsect, nrec in phmap:
            h.write('  X("%s", %d, %d, %d) \\\n' % (mname, first, nsect, nrec))
        h.write("\n")
        for mname, (first, n) in sorted(groups.items()):
            h.write("#define DAT_TILEGRP_%s_SECTOR %d   /* relative to TILEDATA */\n#define DAT_TILEGRP_%s_NSECT %d\n" % (mname, first, mname, n))
    total = os.path.getsize(os.path.join(outdir, "DUKE.DAT"))
    print("DUKE.DAT: %d entries, %d pieces, %.1f MB; shade brightness %s" % (len(table), len(pieces), total / 1e6, bright[:8]))


if __name__ == "__main__":
    main()
