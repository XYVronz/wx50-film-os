import shutil
import struct
import sys
import time
import types
import warnings
from pathlib import Path

warnings.filterwarnings('ignore')

import colour
for m in ['exiv2', 'rawpy', 'lensfunpy', 'pyfftw', 'OpenImageIO']:
    sys.modules[m] = types.ModuleType(m)
numba = types.ModuleType('numba')
def _jit(*a, **kw):
    if len(a) == 1 and callable(a[0]):
        return a[0]
    return lambda fn: fn
numba.njit = _jit
numba.jit = _jit
numba.prange = range
sys.modules['numba'] = numba

base = Path(__file__).resolve().parent
sys.path.insert(0, str(base / 'spektrafilm' / 'src'))

import numpy as np
from spektrafilm_lut_creator.bundles import BundleSpec
from spektrafilm_lut_creator.builders import BundleBuilder

out_cube_dir = base / 'luts' / 'cube_v2'
kit_stocks   = base / 'sdcard_kit' / 'MFILM' / 'STOCKS'
out_cube_dir.mkdir(parents=True, exist_ok=True)
kit_stocks.mkdir(parents=True, exist_ok=True)


def write_wlut(path: Path, name: str, table_f32: np.ndarray, grain: int, halation: int, vignette: int, flags: int = 0):
    arr = np.clip(np.round(table_f32 * 255.0), 0, 255).astype(np.uint8)
    n = 33
    assert arr.size == n * n * n * 3
    header = struct.pack(
        '<4sHH32sBBBB20s',
        b'WLUT', 1, n,
        name.encode('ascii', errors='ignore')[:31],
        grain, halation, vignette, flags,
        b'\x00' * 20,
    )
    path.write_bytes(header + arr.tobytes())


def parse_cube(cube_path: Path) -> np.ndarray:
    vals = []
    size = 0
    for line in cube_path.read_text(encoding='utf-8').splitlines():
        s = line.strip()
        if not s or s.startswith('#'):
            continue
        if s.startswith('LUT_3D_SIZE'):
            size = int(s.split()[1])
            continue
        if s[0].isdigit() or s[0] == '-' or s[0] == '.':
            parts = s.split()
            if len(parts) == 3:
                vals.append((float(parts[0]), float(parts[1]), float(parts[2])))
    arr = np.array(vals, dtype=np.float32)
    assert size == 33 and arr.shape == (33**3, 3)
    return arr


def bake_spektralab(slug: str, film: str, prt: str, stops: float = 2.47) -> np.ndarray:
    t0 = time.time()
    spec = BundleSpec(
        name=slug,
        film_profile=film,
        print_profiles=(prt,),
        input_color_space='sRGB',
        output_color_space='sRGB',
        topology='1lut',
        resolution=33,
        stops_above_midgray=stops,  # 关键修复！2.47 = 原生 sRGB 准确曝光（彻底解决 +1.5EV 过曝泛白！）
    )
    builder = BundleBuilder(spec)
    bundle = builder.build()
    target_dir = out_cube_dir / slug
    if target_dir.exists():
        shutil.rmtree(target_dir)
    builder.write(bundle, target_dir)
    cube_file = list(target_dir.rglob('*.cube'))[0]
    arr = parse_cube(cube_file)
    # 轻微拉伸高光纸白端点，避免纸白上限压在 218 显得发灰，同时保持温柔高光滚降
    p_max = float(np.percentile(arr, 99.8))
    if 0.72 < p_max < 0.96:
        arr = np.clip(arr / (p_max / 0.97), 0.0, 1.0)
    print(f'  [{slug:16s}] baked in {time.time()-t0:.1f}s  mid50={(arr[16*33*33+16*33+16]*255).round().astype(int).tolist()}', flush=True)
    return arr


def apply_japanese_fuji_grade(arr: np.ndarray, cyan_shadow: float, blue_hi: float,
                              green_boost: float, red_cool: float, contrast: float, lift: float) -> np.ndarray:
    """日系富士 Frontier SP-3000 清透蓝绿小清新调校（保留真实底片非线性，只做精准色彩矩阵与分区调色）"""
    a = arr.copy()
    luma = 0.299 * a[:, 0] + 0.587 * a[:, 1] + 0.114 * a[:, 2]
    sh_w = np.clip(1.0 - luma * 1.6, 0.0, 1.0)
    mid_w = np.clip(1.0 - np.abs(luma - 0.48) * 2.2, 0.0, 1.0)
    hi_w = np.clip((luma - 0.45) * 1.8, 0.0, 1.0)

    # 暗部清冷青绿、中灰清爽微青、高光透亮带淡淡日系冷青蓝
    a[:, 0] = a[:, 0] - red_cool * (0.65 * sh_w + 0.55 * mid_w) - 0.012 * hi_w
    a[:, 1] = a[:, 1] + green_boost * (0.60 * sh_w + 0.70 * mid_w) + 0.010 * hi_w
    a[:, 2] = a[:, 2] + cyan_shadow * (0.85 * sh_w + 0.65 * mid_w) + blue_hi * hi_w

    # 保持肤色/暖色不过度发青（只在红明显大于蓝的暖色区域略微保护温暖肤色）
    warm_mask = np.clip((a[:, 0] - a[:, 2]) * 2.5, 0.0, 1.0) * mid_w
    a[:, 0] += 0.018 * warm_mask
    a[:, 1] += 0.006 * warm_mask

    # 清爽空气感对比度与极轻微暗部提亮
    a = (a - 0.5) * contrast + 0.5 + lift * sh_w[:, None]
    return np.clip(a, 0.0, 1.0).astype(np.float32)


def main():
    t_all = time.time()
    print('=== RE-BAKING ALL 13 SPEKTRALAB COLOR LUTS WITH ACCURATE sRGB EXPOSURE (stops=2.47) ===', flush=True)

    # 1. 柯达经典负片 & 电影卷四剑客 (准确曝光 2.47，不发灰、不过曝！)
    COLOR_SPECS = [
        ('PORTRA40.LUT', 'Kodak Portra 400',   'kodak_portra_400',   'kodak_portra_endura',             2.52, 34, 20, 18),
        ('PORTRA80.LUT', 'Kodak Portra 800',   'kodak_portra_800',   'kodak_portra_endura',             2.55, 58, 34, 24),
        ('GOLD200.LUT',  'Kodak Gold 200',     'kodak_gold_200',     'kodak_endura_premier',            2.50, 40, 22, 20),
        ('UMAX400.LUT',  'Kodak UltraMax 400', 'kodak_ultramax_400', 'kodak_endura_premier',            2.50, 50, 24, 22),
        ('EKTAR100.LUT', 'Kodak Ektar 100',    'kodak_ektar_100',    'kodak_endura_premier',            2.45, 22, 18, 20),
        ('V3_500T.LUT',  'Kodak 5219 (500T)',  'kodak_vision3_500t', 'kodak_2383',                      2.55, 52, 95, 24),
        ('V3_250D.LUT',  'Kodak 5207 (250D)',  'kodak_vision3_250d', 'kodak_2383',                      2.52, 38, 68, 22),
        ('K5213.LUT',    'Kodak 5213 (200T)',  'kodak_vision3_200t', 'kodak_2383',                      2.55, 42, 78, 22),
        ('K5203.LUT',    'Kodak 5203 (50D)',   'kodak_vision3_50d',  'kodak_2383',                      2.48, 20, 50, 18),
    ]
    for lut83, disp, film, prt, stops, grain, hal, vig in COLOR_SPECS:
        arr = bake_spektralab(lut83[:-4], film, prt, stops=stops)
        # 5219/5213 钨丝灯电影卷轻微强化冷青暗部电影感，更有银幕味
        if lut83 in ('V3_500T.LUT', 'K5213.LUT'):
            luma = 0.299 * arr[:, 0] + 0.587 * arr[:, 1] + 0.114 * arr[:, 2]
            sh = np.clip(1.0 - luma * 1.9, 0.0, 1.0)
            arr[:, 0] = np.clip(arr[:, 0] - 0.022 * sh, 0.0, 1.0)
            arr[:, 1] = np.clip(arr[:, 1] + 0.010 * sh, 0.0, 1.0)
            arr[:, 2] = np.clip(arr[:, 2] + 0.028 * sh, 0.0, 1.0)
        write_wlut(kit_stocks / lut83, disp, arr, grain, hal, vig, flags=0)

    # 2. 富士日系 4 卷：准确曝光基底 + 正宗日系 Frontier 蓝绿小清新调色！
    arr_c200 = bake_spektralab('FUJIC200', 'fujifilm_c200',     'fujifilm_crystal_archive_typeii', stops=2.48)
    arr_pro  = bake_spektralab('PRO400H',  'fujifilm_pro_400h', 'fujifilm_crystal_archive_typeii', stops=2.52)
    arr_xtra = bake_spektralab('XTRA400',  'fujifilm_xtra_400', 'fujifilm_crystal_archive_typeii', stops=2.48)

    # 富士 C200：清爽明亮日常绿+淡暖阳
    c200_out = apply_japanese_fuji_grade(arr_c200, cyan_shadow=0.028, blue_hi=0.012, green_boost=0.028, red_cool=0.016, contrast=1.03, lift=0.010)
    write_wlut(kit_stocks / 'FUJIC200.LUT', 'Fujicolor C200', c200_out, 38, 20, 20, flags=0)

    # 富士业务 400 (GYOMU400)：正宗日系蓝绿色小清新！！清透青蓝天空、鲜翠微青绿暗部、干净清凉空气感！
    gyomu_base = 0.55 * arr_xtra + 0.45 * arr_c200
    gyomu_out = apply_japanese_fuji_grade(gyomu_base, cyan_shadow=0.058, blue_hi=0.036, green_boost=0.044, red_cool=0.036, contrast=1.04, lift=0.016)
    write_wlut(kit_stocks / 'GYOMU400.LUT', 'Fujicolor Gyomu 400', gyomu_out, 48, 18, 20, flags=0)

    # 富士 Pro 400H：日系奶油粉青色（低饱和柔美淡青蓝、高光清透奶油质感）
    pro_out = apply_japanese_fuji_grade(arr_pro, cyan_shadow=0.042, blue_hi=0.028, green_boost=0.026, red_cool=0.022, contrast=0.98, lift=0.020)
    write_wlut(kit_stocks / 'PRO400H.LUT', 'Fujifilm Pro 400H', pro_out, 34, 18, 16, flags=0)

    # 富士 X-Tra 400：经典街头翠绿微紫暗部 + 强反差
    xtra_out = apply_japanese_fuji_grade(arr_xtra, cyan_shadow=0.036, blue_hi=0.018, green_boost=0.040, red_cool=0.020, contrast=1.06, lift=0.008)
    write_wlut(kit_stocks / 'XTRA400.LUT', 'Fujifilm X-Tra 400', xtra_out, 48, 22, 22, flags=0)

    print(f'\nDONE in {time.time()-t_all:.1f}s! Verifying neutral grey 50% across all 16 stocks:')
    for p in sorted(kit_stocks.glob('*.LUT')):
        lut = np.frombuffer(p.read_bytes()[64:], dtype=np.uint8).reshape(33, 33, 33, 3)
        print(f'  {p.name:13s} | 0%={lut[0,0,0].tolist()}  25%={lut[8,8,8].tolist()}  50%={lut[16,16,16].tolist()}  75%={lut[24,24,24].tolist()}  100%={lut[32,32,32].tolist()}')


if __name__ == '__main__':
    main()
