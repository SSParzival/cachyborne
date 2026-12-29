#!/usr/bin/env python3
"""Linux setup and direct execution. Launch never imports the ingestion tools."""
import argparse
import fcntl
import json
import shlex
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import uuid
from bbport_i18n import language, tr

ROOT = Path(__file__).resolve().parents[1]
from cachyborne_options import INI_DEFAULTS, RETIRED_ENV, state_dir, validate_ini
CONFIG = state_dir('XDG_CONFIG_HOME', 'config')
DATA = state_dir('XDG_DATA_HOME', 'data')
RAM_ROOT = Path('/dev/shm') / f'cachyborne_ram_{os.getuid()}'
CACHE = state_dir('XDG_CACHE_HOME', 'cache')
from bbport_graphics_memory import GRAPHICS_VRAM_MODES, direct_pool_mb, graphics_vram_layout, validate_heap_patches

DEFAULTS = dict(fault_wait=False, voice_language='eng', memory_profile='16gb', pinning=True, p_cpus='0-11', e_cpus='12-19', ramdisk=False,
                gamemode=False, radv=True, gamescope=False, hdr=False, vrr=True,
                gamescope_fsr=False, width=2560, height=1440, fps='90', fps_limit=90,
                aniso='16', pipe_rest='auto', cache_read_ahead=True, auto_prune=True,
                shader_recipes='', image_shapes='', readbacks='', output_auto=False, upscaler='fsr411', output_res='2560x1440', render_res='2560x1440',
                fullscreen=True, present_mode='mailbox', audio=True, gamepad='',
                scheduler='current', fsr4_dir='', fsr411_dll='', fsr411_loader='', fsr412_driver='', dlss_fg_library='', dlss_library='', fsr411_dir=str(DATA / 'fsr4_412'), mods_dir='', mods_enabled=True, mods_config='', change_appearance=False, rebirth=False, messenger_gifts=False,
                patches_dir='', patches_config='', user_dir='', runtime_env={'BB_GUEST_VRAM':'0'}, original_settings={},
                runtime_ini=INI_DEFAULTS | {'preset': '0', 'sharpen': '1', 'sharpness': '0.35', 'object_motion': '1',
                             'show_fps': '0', 'menu_language': 'es', 'live_resolution': '0', 'effect_chromatic_aberration': '0', 'effect_dof': '0',
                             'effect_motion_blur': '0', 'skip_intro': '1'})
ICON_URL = ('https://image.api.playstation.com/vulcan/img/rnd/202010/2614/'
            'O2Z66UWrZH8zcejxopwWxhGu.png?w=512&h=512')
ARTIFACTS = ('boot-linked.bin', 'patches.bin', 'content.bin', 'bbport.ini')
# Setup-only stages of the linked image (~300 MB); launch never reads them.
INTERMEDIATES = ('boot.bin', 'boot-libc.bin', 'eboot.elf')


def read_json(path, fallback=None):
    try:
        return json.loads(path.read_text())
    except FileNotFoundError:
        if fallback is not None:
            return fallback
        raise RuntimeError(tr('Run cachyborne-setup first: no prepared game profile.'))


def atomic_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    fd, temporary = tempfile.mkstemp(dir=path.parent, prefix='.profile-')
    try:
        with os.fdopen(fd, 'w') as stream:
            json.dump(value, stream, indent=2)
            stream.write('\n')
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def preferences():
    profile = read_json(CONFIG / 'game_profile.json', {})
    prepared = profile.get('settings', {})
    personal = read_json(CONFIG / 'defaults.json', {})
    draft = read_json(CONFIG / 'settings.json', {})
    active_ini = {}
    path = Path(profile.get('prepared', DATA / 'missing')) / 'bbport.ini'
    if path.is_file():
        for line in path.read_text().splitlines():
            if '=' in line and not line.lstrip().startswith(('#', ';')):
                key, value = line.split('=', 1)
                active_ini[key.strip()] = value.strip()
    result = DEFAULTS | personal | prepared | draft
    original = dict(result.get('original_settings', {}))
    previous_readbacks = original.pop('readbacks', '')
    if not any('readbacks' in saved for saved in (personal, prepared, draft)):
        result['readbacks'] = previous_readbacks
    for key in ('preupload', 'memory_model', 'as_0_3'):
        original.pop(key, None)
    result['original_settings'] = original
    draft_path = CONFIG / 'settings.json'
    active_is_newer = path.is_file() and (not draft_path.is_file() or path.stat().st_mtime_ns > draft_path.stat().st_mtime_ns)
    changes = (draft.get('runtime_ini', {}) | active_ini) if active_is_newer else (active_ini | draft.get('runtime_ini', {}))
    result['runtime_ini'] = dict(DEFAULTS['runtime_ini']) | personal.get('runtime_ini', {}) | prepared.get('runtime_ini', {}) | changes
    saved_ini = [saved.get('runtime_ini', {}) for saved in (personal, prepared, draft)] + [active_ini]
    if not any('anti_aliasing' in ini for ini in saved_ini) and result['runtime_ini'].get('effect_game_aa') == '0':
        result['runtime_ini']['anti_aliasing'] = 'off'
    for key in ('upscaler', 'output_res'):
        if key in active_ini and active_ini[key] != 'auto' and (active_is_newer or key not in draft):
            result[key] = active_ini[key]
    frame_gen = result['runtime_ini'].get('frame_generation')
    if frame_gen in ('0', '1'):
        result['runtime_ini']['frame_generation'] = 'fsr3' if frame_gen == '1' else 'off'
    return result


def save_preferences(settings, as_default=False):
    """Persist intent independently of game ingestion or optional runtime dependencies."""
    import copy
    snapshot = copy.deepcopy(settings)
    atomic_json(CONFIG / 'settings.json', snapshot)
    if as_default:
        atomic_json(CONFIG / 'defaults.json', snapshot)
    return snapshot


NATIVE_60_ENV = dict(BB_GPU_SPIN_US='0', BB_PIPE_SPIN_US='0',
                     BB_LIMITER_MARGIN_US='auto', BB_PACE_STABLE='1')


def performance_settings(current=None, target='90'):
    """A target, not a frame-rate guarantee; preserve bindings, mods and user directories."""
    import copy
    settings = copy.deepcopy(DEFAULTS if current is None else DEFAULTS | current)
    settings['runtime_ini'] = dict(DEFAULTS['runtime_ini']) | settings.get('runtime_ini', {})
    settings.update(fps=target, fps_limit=int(target), pinning=True, ramdisk=False, radv=True, vrr=True)
    chosen_upscaler = current.get('upscaler') if current and 'upscaler' in current else DEFAULTS['upscaler']
    native_res = target in ('60', '90')
    settings.update(upscaler=chosen_upscaler, output_auto=False, output_res='2560x1440', render_res='2560x1440' if native_res else '1706x960',
                    width=2560, height=1440, p_cpus='0-11', e_cpus='12-19',
                    voice_language='eng', present_mode='mailbox')
    settings['original_settings'] = dict(settings.get('original_settings', {})) | dict(language='20', ui_language='es', vrr=True)
    for key in ('texture_quality', 'vbao', 'anti_aliasing', 'effect_ssao', 'effect_dynamic_shadows',
                'contact_shadows', 'pcss', 'effect_bloom', 'light_grid_opt', 'sharpen', 'sharpness',
                'frame_generation', 'frame_generation_multiplier'):
        settings['runtime_ini'][key] = DEFAULTS['runtime_ini'][key]
    settings['runtime_ini'].update(menu_language='es', preset='0' if native_res else '1', effect_chromatic_aberration='0', effect_dof='0', effect_motion_blur='0', live_resolution='0')
    settings['runtime_ini'].update(upscaler=settings['upscaler'], output_res=settings['output_res'])
    # Clear conflicting old editor overrides when explicitly applying a recommended preset.
    for key in ('BB_FPS', 'BB_FPS_LIMIT', 'BB_FRAME_HOOKS', 'BB_VBLANK_HZ', 'BB_UPSCALER', 'BB_UPSCALE_PRESET', 'BB_RENDER_RES',
                'BB_OUTPUT_RES', 'BB_PC_MODEL', 'BB_GUEST_IN_PLACE', 'BB_AS_0_3', 'BB_VOICE_LANGUAGE',
                'BB_LANGUAGE', 'BB_MENU_LANGUAGE', 'BB_PRESENT_MODE', 'BB_P_CPUS', 'BB_E_CPUS',
                *NATIVE_60_ENV, 'BB_PACE_CATCHUP', 'BB_NATIVE_FLIP_PACING'):
        settings['runtime_env'].pop(key, None)
    if target in ('60', '90'):
        # CPU-facing guest data must stay cached; GPU resources and mirrors
        # still use VRAM. BAR reads of both graphics heaps measured 10-11 FPS.
        settings['runtime_env']['BB_GUEST_VRAM'] = '0'
        settings['runtime_env'].pop('BB_GUEST_VRAM_RANGES', None)
    if target == '60':
        settings['runtime_env'].update(NATIVE_60_ENV)
    return settings


def validate_settings(s):
    import re
    if not isinstance(s.get('change_appearance', False), bool):
        raise ValueError('La opción del espejo debe ser booleana')
    if not isinstance(s.get('rebirth', False), bool):
        raise ValueError('La opción del altar debe ser booleana')
    if not isinstance(s.get('messenger_gifts', False), bool):
        raise ValueError('La opción de regalos de mensajeros debe ser booleana')
    if s.get('rebirth', False) and (s.get('original_settings', {}).get('online', False) or
            str(s.get('runtime_env', {}).get('BB_ONLINE', '0')).startswith('1') or
            str(s.get('runtime_env', {}).get('BB_BBSC', '0')).startswith('1')):
        raise ValueError('El renacimiento del altar requiere el modo sin conexión')
    validate_ini(s.get('runtime_ini', {}))
    for key in ('p_cpus', 'e_cpus'):
        if not re.fullmatch(r'\d+(?:-\d+)?(?:,\d+(?:-\d+)?)*', s[key]):
            raise ValueError(tr('Invalid CPU list: {}').format(key))
        for span in s[key].split(','):
            bounds = list(map(int, span.split('-')))
            if not (0 <= bounds[0] <= bounds[-1] < 1024):
                raise ValueError(tr('Invalid CPU range: {}={}').format(key, span))
    from cachyborne_options import VOICE_LANGUAGES
    if s.get('voice_language', 'eng') not in dict(VOICE_LANGUAGES):
        raise ValueError('Idioma de voces no compatible')
    if s['memory_profile'] != '16gb':
        raise ValueError(tr('Unsupported memory profile; expected 16gb'))
    if s['fps'] not in ('30', '60', '90', '120', '144', '165', 'uncap'):
        raise ValueError(tr('Unsupported FPS'))
    if not 0 <= int(s.get('fps_limit', 0)) <= 1000:
        raise ValueError(tr('Invalid custom FPS limit'))
    for key, value in s.get('runtime_env', {}).items():
        if not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', key) or not isinstance(value, str) or '\0' in value:
            raise ValueError(tr('Invalid runtime environment variable: {}').format(key))
    for key, value in s.get('runtime_ini', {}).items():
        if not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9.]*', key) or any(c in str(value) for c in '\r\n\0'):
            raise ValueError(tr('Invalid game setting: {}').format(key))
    if s['upscaler'] not in ('off', 'fsr3', 'fsr4', 'fsr411', 'dlss', 'taa', 'fsr1'):
        raise ValueError(tr('Unsupported upscaler'))
    for key in ('output_res', 'render_res'):
        match = re.fullmatch(r'(\d+)x(\d+)', s[key])
        if not match or not (320 <= int(match[1]) <= 16384 and 200 <= int(match[2]) <= 16384):
            raise ValueError(tr('Invalid resolution: {}').format(key))
    if s['present_mode'] not in ('fifo', 'fiforelaxed', 'mailbox', 'immediate'):
        raise ValueError(tr('Unsupported presentation mode'))
    if str(s.get('aniso', '16')) not in ('16', '8', '4', '0'):
        raise ValueError('Filtrado anisotrópico no válido')
    if str(s.get('pipe_rest', 'auto')) not in ('auto', '0', 'always'):
        raise ValueError('Modo de reposo de DrawPipe no válido')
    if not isinstance(s.get('cache_read_ahead', True), bool) or not isinstance(s.get('auto_prune', True), bool):
        raise ValueError('Las opciones de almacenamiento y lectura anticipada deben ser booleanas')
    if s['scheduler'] not in ('current', 'scx_lavd', 'scx_bpfland'):
        raise ValueError(tr('Unsupported scheduler'))
    for key in ('width', 'height'):
        if not 200 <= int(s[key]) <= 16384:
            raise ValueError(tr('Invalid Gamescope {}').format(key))


def prepare_online_settings(settings, user):
    env = settings.get('runtime_env', {})
    if env.get('BB_ONLINE') != '1':
        return
    module = ROOT / 'out/gpu/libbbnet20.so'
    if not module.is_file():
        raise RuntimeError(tr('The online module must be built before enabling online play.'))
    sys.path.insert(0, str(ROOT / 'scripts'))
    import online
    if env.get('BB_NET_BACKEND') == 'thd':
        if not env.get('BB_THD_TOKEN') or not env.get('BB_THD_ONLINE_ID'):
            raise RuntimeError(tr("Sign in to The Hunter's Dream in Online y cuentas first."))
        path, base = online.write_thd_overrides(user, env.get('BB_COMMUNITY_SERVER'))
        env.update(BB_THD_SERVER=f'{base}:18671', BB_THD_AUTH=base)
    else:
        custom = user / 'host_overrides.custom.json'
        path = custom if custom.is_file() else user / 'host_overrides.json'
        if not custom.is_file():
            community = online.community_address(env.get('BB_COMMUNITY_SERVER'))
            host = community.split('://', 1)[1]
            overrides = {online.GAME_SERVER: community}
            webapi = env.get('BB_SHADNET_WEBAPI', '')
            if webapi:
                overrides.update({f'{scheme}://{host}:{online.COMMUNITY_API_PORT}/summon_messenger': webapi
                                  for scheme in ('http', 'https')})
            user.mkdir(parents=True, exist_ok=True)
            atomic_json(path, overrides)
    env.update(SHADPS4_HTTP_HOST_OVERRIDES_JSON=str(path), BB_NET_MODULE=str(module), BB_NET_GEN='20')


def shell_logging_lines(profile):
    logs = shlex.quote(str(DATA / 'logs'))
    return ['if [[ ${BB_SAVE_LOG:-0} == 1 ]]; then',
            f'    logs={logs}; mkdir -p -- "$logs"',
            '    printf -v stamp "%(%Y%m%d_%H%M%S)T" -1; stamp="${stamp}_$$"',
            '    export BB_FRAME_STATS=1 BB_FRAME_LOG="$logs/$stamp.frames.csv" BB_READBACK_LOG="$logs/$stamp.readbacks.csv"',
            '    exec >> "$logs/$stamp.log" 2>&1', 'fi']


def configure_logging(profile, env):
    if env.get('BB_SAVE_LOG') != '1':
        return
    logs = DATA / 'logs'
    logs.mkdir(parents=True, exist_ok=True)
    prune_old_logs(logs, keep_groups=8)
    stamp = time.strftime('%Y%m%d_%H%M%S') + f'_{os.getpid()}'
    env.update(BB_FRAME_STATS='1', BB_FRAME_LOG=str(logs / (stamp + '.frames.csv')),
               BB_READBACK_LOG=str(logs / (stamp + '.readbacks.csv')))
    with (logs / (stamp + '.log')).open('a') as stream:
        os.dup2(stream.fileno(), 1)
        os.dup2(stream.fileno(), 2)


def public_environment(env):
    return {key: ('[redacted]' if any(secret in key.upper() for secret in ('TOKEN', 'PASSWORD', 'AUTH', 'TROPHY_KEY')) else value)
            for key, value in env.items() if key.startswith(('BB_', 'RADV_', 'MESA_', 'AMD_VULKAN', 'VK_'))}


def direct_memory_mb(settings):
    return direct_pool_mb(settings)


def amd_gtt_budget(sysfs=Path('/sys/class/drm')):
    budgets = []
    for card in sysfs.glob('card[0-9]*'):
        try:
            if (card / 'device/vendor').read_text().strip() == '0x1002':
                budgets.append((int((card / 'device/mem_info_gtt_total').read_text()), card / 'device/mem_info_gtt_total'))
        except (OSError, ValueError): pass
    return max(budgets, default=(0, None))


def gpu_bar_budget(env):
    """Query the selected Vulkan device without SDL, a window or an audio device."""
    try:
        result = subprocess.run([str(ROOT / 'out/bb-gpu-capabilities'), '--memory-budget'],
                                env=os.environ | env, text=True, capture_output=True,
                                check=True, timeout=10)
        info = json.loads(result.stdout)
        if info['vendor'] == 0x1002 and info['discrete'] is True:
            return max(0, int(info['bar_budget']))
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError):
        pass
    return 0


def graphics_vram_environment(settings, env):
    """Bind exactly the two patched heaps; the retail default ranges are too short at 1440p."""
    mode = env.get('BB_GUEST_VRAM')
    if mode not in GRAPHICS_VRAM_MODES:
        return {}
    ranges, _ = graphics_vram_layout(settings, mode)
    if env.get('BB_GUEST_VRAM_RANGES', ranges) != ranges:
        raise ValueError('BB_GUEST_VRAM_RANGES no coincide con los heaps gráficos preparados.')
    if (env.get('BB_GUEST_MEMORY', 'dmabuf') != 'dmabuf' or
            any(env.get(key) == '0' for key in ('BB_PC_MODEL', 'BB_GUEST_IN_PLACE', 'BB_LAYER_MEMORY')) or
            env.get('BB_GUEST_LAZY') == '1'):
        raise ValueError('VRAM graphics requiere dma-buf, memoria in-place y BB_LAYER_MEMORY=1 sin lazy.')
    for key, maximum in (('BB_DMEM_EXTRA_MB', 256), ('BB_RENDER_RESOURCE_CACHE_MB', 256)):
        try:
            valid = 0 <= int(env.get(key, str(maximum))) <= maximum
        except ValueError:
            valid = False
        if not valid:
            raise ValueError(f'{key} excede la reserva validada de {maximum} MiB.')
    return {'BB_GUEST_VRAM_RANGES': ranges, 'BB_GUEST_MEMORY': 'dmabuf',
            'BB_GUEST_LAZY': '0', 'BB_LAYER_MEMORY': '1'}


def check_memory_budget(settings):
    env = os.environ | settings.get('runtime_env', {})
    graphics = graphics_vram_environment(settings, env)
    # A requested VRAM mode is not proof of capacity or of actual placement.
    vram_bytes = 0
    if graphics:
        _, vram_bytes = graphics_vram_layout(settings, env['BB_GUEST_VRAM'])
        required_vram = vram_bytes + (3072 << 20)  # render targets, mirrors, compositor headroom
        if gpu_bar_budget(env) < required_vram:
            raise ValueError('VRAM BAR insuficiente o no verificable para los heaps gráficos y reserva de 3072 MiB.')
    budget, _ = amd_gtt_budget()
    if not budget and (graphics or direct_memory_mb(settings) > 5056):
        raise ValueError(f'No se puede verificar GTT para el pool de {direct_memory_mb(settings)} MiB del perfil de 16 GB.')
    required = (direct_memory_mb(settings) + 256 + 512) * 1024**2 - vram_bytes
    if budget and required > budget:
        if graphics:
            raise ValueError(f'GTT insuficiente: tras ubicar los heaps gráficos en VRAM se requieren '
                             f'{required // 1024**2} MiB, disponibles {budget // 1024**2} MiB.')
        raise ValueError(f'La resolución interna requiere un pool GPU de {direct_memory_mb(settings)} MiB, '
                         f'pero GTT dispone de {budget // 1024**2} MiB. '
                         'Usa como máximo 1916x1078 internos con salida 2560x1440 y FSR 4; '
                         '1440p nativo supera el presupuesto de este perfil de memoria.')


def preparation_status(settings):
    """Cheap preliminary checks for the GUI; setup still validates the full dump."""
    game = Path(settings.get('game') or '').expanduser()
    for relative in ('eboot.bin', 'sce_sys/param.sfo', 'dvdroot_ps4'):
        if not (game / relative).exists():
            return f'Falta {relative}. Selecciona un dump descifrado con la actualización 1.09.'
    from cachyborne_options import available_languages, fsr4_problem
    if not available_languages(game):
        return 'Faltan archivos completos de textos en dvdroot_ps4/msg.'
    try:
        check_memory_budget(settings)
    except ValueError as error:
        return str(error)
    if settings.get('upscaler') == 'fsr4':
        assets = settings.get('fsr4_dir') or settings.get('runtime_env', {}).get('BB_FSR4_DIR') or ROOT / 'fsr4_shaders'
        issue = fsr4_problem(Path(assets).expanduser(), settings['output_res'], settings.get('runtime_ini', {}).get('preset', '1'))
        if issue:
            return issue + '. Al preparar se usará FSR 3.1.'
    elif settings.get('upscaler') == 'fsr411':
        from bbport_assets import fsr411_problem
        assets = settings.get('fsr411_dir') or settings.get('runtime_env', {}).get('BB_FSR411_DIR') or ROOT / 'fsr4_411'
        issue = fsr411_problem(Path(assets).expanduser(), settings['output_res'], int(settings.get('runtime_ini', {}).get('preset', '1')))
        if issue:
            return issue + '. Al preparar se usará FSR 3.1.'
    return 'Archivos básicos e idiomas disponibles. Preparar verificará identidad y todos los assets DCX.'


def directory_bytes(path):
    """Best-effort recursive byte size without following symlinks."""
    root = Path(path)
    if not root.exists():
        return 0
    if root.is_symlink() or root.is_file():
        try:
            return root.stat(follow_symlinks=False).st_size
        except OSError:
            return 0
    total = 0
    for base, _dirs, files in os.walk(root, followlinks=False):
        for name in files:
            try:
                total += os.stat(os.path.join(base, name), follow_symlinks=False).st_size
            except OSError:
                pass
    return total


def active_generation_dir(prepared_root=None, profile_path=None):
    """Return resolved path of the currently published prepared generation, if any."""
    prepared_root = Path(prepared_root or (DATA / 'prepared')).resolve()
    profile_path = Path(profile_path or (CONFIG / 'game_profile.json'))
    if not profile_path.exists():
        return None
    try:
        resolved_parent = profile_path.resolve().parent
        if resolved_parent.parent == prepared_root:
            return resolved_parent
    except OSError:
        pass
    profile = read_json(profile_path, {})
    prepared = profile.get('prepared') if isinstance(profile, dict) else None
    if prepared:
        candidate = Path(prepared).resolve()
        if candidate.parent == prepared_root and candidate.is_dir():
            return candidate
    return None


def prune_prepared_profiles(prepared_root=None, active_dir=None, keep=1):
    """Remove superseded prepared/<uuid> directories, never deleting the active one."""
    root = Path(prepared_root or (DATA / 'prepared'))
    if not root.is_dir():
        return 0, 0
    keep = max(1, int(keep))
    protected = set()
    active = Path(active_dir).resolve() if active_dir else active_generation_dir(root)
    if active is not None:
        protected.add(active)
    candidates = []
    for entry in root.iterdir():
        if entry.is_symlink() or not entry.is_dir():
            continue
        resolved = entry.resolve()
        if resolved in protected:
            continue
        try:
            candidates.append((entry.stat().st_mtime_ns, resolved))
        except OSError:
            pass
    candidates.sort(reverse=True)
    to_remove = candidates[max(0, keep - (1 if protected else 0)):]
    removed, freed = 0, 0
    for _mtime, target in to_remove:
        freed += directory_bytes(target)
        try:
            shutil.rmtree(target)
            removed += 1
        except OSError:
            pass
    return removed, freed


def prune_old_ramdisk(ram_root=None, active_generation=None, keep_active=True):
    """Remove unused /dev/shm staging directories left by previous generations."""
    root = Path(ram_root or RAM_ROOT)
    if not root.is_dir():
        return 0, 0
    removed, freed = 0, 0
    for entry in root.iterdir():
        if entry.is_symlink() or not entry.is_dir():
            continue
        if keep_active and active_generation and entry.name == active_generation:
            continue
        freed += directory_bytes(entry)
        try:
            shutil.rmtree(entry)
            removed += 1
        except OSError:
            pass
    return removed, freed


def _log_session_key(name):
    for suffix in ('.frames.csv', '.readbacks.csv', '.log'):
        if name.endswith(suffix):
            return name[:-len(suffix)]
    return name


def prune_old_logs(logs_dir=None, keep_groups=8):
    """Keep the newest session log groups and prune older session files."""
    root = Path(logs_dir or (DATA / 'logs'))
    if not root.is_dir():
        return 0, 0
    groups = {}
    for entry in root.iterdir():
        if entry.is_symlink() or not entry.is_file():
            continue
        try:
            st = entry.stat()
        except OSError:
            continue
        key = _log_session_key(entry.name)
        mtime, items = groups.get(key, (0, []))
        items.append((entry, st.st_size))
        groups[key] = (max(mtime, st.st_mtime_ns), items)
    ordered = sorted(groups.values(), key=lambda pair: pair[0], reverse=True)
    removed, freed = 0, 0
    for _mtime, items in ordered[max(0, int(keep_groups)):]:
        for path, size in items:
            try:
                path.unlink()
                removed += 1
                freed += size
            except OSError:
                pass
    return removed, freed


def _stale_cache_targets(settings=None, cache_dir=None):
    user = Path((settings or {}).get('user_dir') or (DATA / 'user')).expanduser()
    cache = Path(cache_dir or CACHE)
    targets = []
    for base in (user / 'shader_cache', cache):
        if not base.is_dir():
            continue
        prev = base / 'previous'
        if prev.is_dir() and not prev.is_symlink():
            targets.append(prev)
        for item in base.rglob('*.tmp'):
            if item.is_file() and not item.is_symlink():
                targets.append(item)
    return targets


CONFIG_CACHE_KEYS = (
    'fps', 'fps_limit', 'upscaler', 'output_res', 'render_res', 'output_auto',
    'present_mode', 'hdr', 'vrr', 'radv', 'aniso', 'pipe_rest', 'readbacks',
    'mods_enabled', 'mods_dir', 'mod_selection', 'patches_dir', 'patch_selection',
    'change_appearance', 'rebirth', 'messenger_gifts', 'large_heaps', 'fsr4_dir', 'fsr411_dir',
)
CONFIG_CACHE_INI_KEYS = (
    'preset', 'sharpen', 'sharpness', 'object_motion', 'vbao', 'anti_aliasing',
    'texture_quality', 'light_grid_opt', 'model_lod', 'frame_generation',
    'frame_generation_multiplier', 'low_latency', 'contact_shadows', 'pcss',
    'fsr4_model', 'live_resolution', 'aspect_ratio', 'frame_clock',
    'effect_chromatic_aberration', 'effect_dof', 'effect_motion_blur',
    'effect_ssao', 'effect_dynamic_shadows', 'effect_ssr', 'effect_bloom',
)


def config_cache_fingerprint(settings):
    """Deterministic fingerprint of settings that affect shader/pipeline/Mesa caches."""
    if not isinstance(settings, dict):
        return ''
    ini = settings.get('runtime_ini') if isinstance(settings.get('runtime_ini'), dict) else {}
    payload = {
        's': {key: settings.get(key) for key in CONFIG_CACHE_KEYS},
        'i': {key: str(ini.get(key, '')) for key in CONFIG_CACHE_INI_KEYS},
    }
    return json.dumps(payload, sort_keys=True, separators=(',', ':'))


def _clear_cache_dir(path):
    """Delete files and subdirectories inside a cache folder without removing the folder or following symlinks."""
    root = Path(path)
    if not root.is_dir() or root.is_symlink():
        return 0
    freed = 0
    for entry in list(root.iterdir()):
        try:
            freed += directory_bytes(entry)
            if entry.is_symlink() or entry.is_file():
                entry.unlink()
            elif entry.is_dir():
                shutil.rmtree(entry)
        except OSError:
            pass
    return freed


def purge_previous_config_caches(previous_profile, new_profile, cache_dir=None):
    """Purge stale shader and Mesa caches when a new configuration replaces a previous one.

    Saves (`savedata/`), backups (`savedata-backups/`), trophies and user libraries are never touched.
    """
    new_settings = (new_profile or {}).get('settings', {}) if isinstance(new_profile, dict) else {}
    old_settings = (previous_profile or {}).get('settings', {}) if isinstance(previous_profile, dict) else {}
    new_user = Path((new_profile or {}).get('user') or new_settings.get('user_dir') or (DATA / 'user')).expanduser()
    old_user_raw = (previous_profile or {}).get('user') or old_settings.get('user_dir')
    old_user = Path(old_user_raw).expanduser() if old_user_raw else None
    new_cache = Path(cache_dir or (new_profile or {}).get('cache') or CACHE)
    old_cache_raw = (previous_profile or {}).get('cache')
    old_cache = Path(old_cache_raw).expanduser() if old_cache_raw else None

    freed = 0
    seen_targets = set()
    for s_obj, c_dir in ((new_settings, new_cache), (old_settings, old_cache or new_cache)):
        for target in _stale_cache_targets(s_obj, c_dir):
            if target in seen_targets:
                continue
            seen_targets.add(target)
            freed += directory_bytes(target)
            try:
                if target.is_dir() and not target.is_symlink():
                    shutil.rmtree(target)
                else:
                    target.unlink()
            except OSError:
                pass

    has_previous = bool(previous_profile) and isinstance(previous_profile, dict)
    changed = has_previous and (
        config_cache_fingerprint(old_settings) != config_cache_fingerprint(new_settings)
        or (old_user is not None and old_user.resolve() != new_user.resolve())
        or (old_cache is not None and old_cache.resolve() != new_cache.resolve())
    )
    if not changed:
        return freed

    cache_dirs = []
    for candidate in (
        old_user / 'shader_cache' if old_user else None,
        new_user / 'shader_cache',
        old_cache / 'mesa' if old_cache else None,
        new_cache / 'mesa',
    ):
        if candidate is not None and candidate not in cache_dirs:
            cache_dirs.append(candidate)
    for target in cache_dirs:
        freed += _clear_cache_dir(target)
    return freed


def _superseded_dist_files(dist_dir=None, version_file=None):
    dist = Path(dist_dir or (ROOT / 'dist'))
    if not dist.is_dir():
        return []
    ver_path = Path(version_file or (ROOT / 'VERSION'))
    current_version = ver_path.read_text().strip() if ver_path.is_file() else ''
    stale = []
    for entry in sorted(dist.iterdir()):
        if not entry.is_file() or entry.is_symlink():
            continue
        name = entry.name
        if not (name.endswith('.tar.gz') or name.endswith('.sha256') or name == 'SHA256SUMS'):
            continue
        if current_version and name.startswith(f'cachyborne-{current_version}'):
            continue
        if name.startswith('cachyborne-'):
            stale.append(entry)
    return stale


def disk_usage_summary(settings=None, keep_logs=3, prepared_root=None, logs_dir=None, dist_dir=None, ram_root=None, cache_dir=None):
    """Report active footprint and safely reclaimable bytes without mutating files."""
    prepared_root = Path(prepared_root or (DATA / 'prepared'))
    logs_dir = Path(logs_dir or (DATA / 'logs'))
    ram_root = Path(ram_root or RAM_ROOT)
    active = active_generation_dir(prepared_root)
    profile = read_json(CONFIG / 'game_profile.json', {})
    use_ramdisk = bool((settings or profile.get('settings', {})).get('ramdisk', False))
    active_gen = profile.get('generation') if isinstance(profile, dict) else None
    prepared_reclaimable = 0
    if prepared_root.is_dir():
        for entry in prepared_root.iterdir():
            if not entry.is_symlink() and entry.is_dir() and entry.resolve() != active:
                prepared_reclaimable += directory_bytes(entry)
    logs_reclaimable = 0
    if logs_dir.is_dir():
        groups = {}
        for entry in logs_dir.iterdir():
            if entry.is_symlink() or not entry.is_file():
                continue
            try:
                st = entry.stat()
            except OSError:
                continue
            key = _log_session_key(entry.name)
            mtime, total = groups.get(key, (0, 0))
            groups[key] = (max(mtime, st.st_mtime_ns), total + st.st_size)
        ordered = sorted(groups.values(), key=lambda pair: pair[0], reverse=True)
        logs_reclaimable = sum(size for _m, size in ordered[max(0, keep_logs):])
    cache_reclaimable = sum(directory_bytes(p) for p in _stale_cache_targets(settings, cache_dir))
    dist_reclaimable = sum(directory_bytes(p) for p in _superseded_dist_files(dist_dir))
    ramdisk_reclaimable = 0
    if ram_root.is_dir():
        for entry in ram_root.iterdir():
            if not entry.is_symlink() and entry.is_dir() and not (use_ramdisk and active_gen and entry.name == active_gen):
                ramdisk_reclaimable += directory_bytes(entry)
    user_dir = Path((settings or {}).get('user_dir') or (DATA / 'user')).expanduser()
    return dict(
        prepared_reclaimable=prepared_reclaimable,
        logs_reclaimable=logs_reclaimable,
        cache_reclaimable=cache_reclaimable,
        dist_reclaimable=dist_reclaimable,
        ramdisk_reclaimable=ramdisk_reclaimable,
        total_reclaimable=prepared_reclaimable + logs_reclaimable + cache_reclaimable + dist_reclaimable + ramdisk_reclaimable,
        prepared_total=directory_bytes(prepared_root),
        logs_total=directory_bytes(logs_dir),
        user_total=directory_bytes(user_dir),
    )


def reclaim_disk_space(settings=None, keep_logs=3, prune_dist=True, prepared_root=None, logs_dir=None, dist_dir=None, ram_root=None, cache_dir=None):
    """Delete only inactive generations, old logs, temporary caches, and superseded releases."""
    prepared_root = Path(prepared_root or (DATA / 'prepared'))
    logs_dir = Path(logs_dir or (DATA / 'logs'))
    ram_root = Path(ram_root or RAM_ROOT)
    profile = read_json(CONFIG / 'game_profile.json', {})
    use_ramdisk = bool((settings or profile.get('settings', {})).get('ramdisk', False))
    active_gen = profile.get('generation') if isinstance(profile, dict) else None
    _, freed_prepared = prune_prepared_profiles(prepared_root, keep=1)
    _, freed_logs = prune_old_logs(logs_dir, keep_groups=keep_logs)
    _, freed_ramdisk = prune_old_ramdisk(ram_root, active_generation=active_gen, keep_active=use_ramdisk)
    freed_cache = 0
    for target in _stale_cache_targets(settings, cache_dir):
        freed_cache += directory_bytes(target)
        try:
            if target.is_dir():
                shutil.rmtree(target)
            else:
                target.unlink()
        except OSError:
            pass
    freed_dist = 0
    if prune_dist:
        for path in _superseded_dist_files(dist_dir):
            freed_dist += directory_bytes(path)
            try:
                path.unlink()
            except OSError:
                pass
    freed_total = freed_prepared + freed_logs + freed_cache + freed_dist + freed_ramdisk
    return dict(freed_bytes=freed_total, prepared=freed_prepared, logs=freed_logs,
                caches=freed_cache, dist=freed_dist, ramdisk=freed_ramdisk)


def setup(game, settings=None):
    import copy
    s = copy.deepcopy(preferences() if settings is None else settings)
    if s.get('original_settings'):
        from cachyborne_options import reconcile
        s = reconcile(s)
    validate_settings(s)
    if s.get('output_auto'):
        from cachyborne_options import monitor_output
        s['output_res'] = monitor_output(ROOT, s.get('original_settings', {}).get('display', ''))
        sys.path.insert(0, str(ROOT / 'scripts'))
        import patches
        sizing = dict(s.get('runtime_ini', {}), output_res=s['output_res'], upscaler=s['upscaler'])
        scaled = patches.scaled_sizes(sizing)
        size = scaled[0] if scaled else patches.render_size(sizing) or patches.output_size(sizing)
        if size:
            s['render_res'] = f'{size[0]}x{size[1]}'
    setup_env = os.environ | s.get('runtime_env', {})
    if setup_env.get('BB_SKIP_GAME_CHECK') == '1':
        raise RuntimeError(tr('Setup requires validation; unset BB_SKIP_GAME_CHECK.'))
    if s['upscaler'] == 'fsr4':
        from cachyborne_options import fsr4_problem
        assets = Path(s.get('fsr4_dir') or s.get('runtime_env', {}).get('BB_FSR4_DIR') or ROOT / 'fsr4_shaders').expanduser().resolve()
        issue = fsr4_problem(assets, s['output_res'], s.get('runtime_ini', {}).get('preset', '1'))
        if issue:
            print(issue + '. Se usará FSR 3.1; instala assets con tools/fetch_fsr4_assets.sh para FSR 4.', file=sys.stderr)
            s['upscaler'] = 'fsr3'
            s.setdefault('runtime_ini', {})['upscaler'] = 'fsr3'
            s.setdefault('runtime_env', {}).pop('BB_UPSCALER', None)
        else:
            s.setdefault('runtime_env', {})['BB_FSR4_DIR'] = str(assets)
    elif s['upscaler'] == 'fsr411':
        from bbport_assets import fsr411_problem
        assets = Path(s.get('fsr411_dir') or s.get('runtime_env', {}).get('BB_FSR411_DIR') or ROOT / 'fsr4_411').expanduser().resolve()
        issue = fsr411_problem(assets, s['output_res'], int(s.get('runtime_ini', {}).get('preset', '1')))
        if issue:
            print(issue + '. Se usará FSR 3.1; genera assets con tools/fsr4cap/build_assets.sh para FSR 4.1.1.', file=sys.stderr)
            s['upscaler'] = 'fsr3'
            s.setdefault('runtime_ini', {})['upscaler'] = 'fsr3'
            s.setdefault('runtime_env', {}).pop('BB_UPSCALER', None)
        else:
            s.setdefault('runtime_env', {})['BB_FSR411_DIR'] = str(assets)
    game = Path(game).expanduser().resolve(strict=True)
    if not (ROOT / 'out/bb-probe').is_file():
        raise RuntimeError(tr('Build first: bash build.sh'))
    sys.path.insert(0, str(ROOT / 'scripts'))
    import game_check
    import mods
    mod_layers = mods.layers_for_game(game, s['mods_dir'] or DATA / 'mods',
                                     s.get('mod_selection', Path(s['mods_config']).expanduser() if s['mods_config'] else CONFIG / 'mods.json'),
                                     s.get('mods_enabled', True))
    from cachyborne_options import validate_game_language
    validate_game_language(s, game)
    setup_env = os.environ | s.get('runtime_env', {})
    check_memory_budget(s)
    image_hash = game_check.image_sha256(game)
    problem = game_check.problem(game, image_hash)
    if problem:
        raise RuntimeError(game_check.explain(*problem, language=language()))
    subprocess.run([sys.executable, str(ROOT / 'scripts/game_check.py'), str(game)], check=True, env=setup_env)
    live = str(s.get('runtime_ini', {}).get('live_resolution', '0'))
    if live == 'auto':
        from cachyborne_options import ensure_capabilities_tool
        probe = ensure_capabilities_tool(ROOT)
        detected = '0'
        try:
            detected = subprocess.check_output([str(probe), '--live-resolution'], text=True, env=setup_env).strip()
        except (OSError, subprocess.SubprocessError):
            detected = '1'
        s.setdefault('runtime_ini', {})['live_resolution'] = '1' if detected == '1' else '0'
    if s['upscaler'] == 'taa':
        s.setdefault('runtime_ini', {})['live_resolution'] = '1'
    if s['upscaler'] == 'fsr411':
        assets = Path(s['fsr411_dir'] or ROOT / 'fsr4_411').expanduser().resolve()
        # The full replay asset set is checked by the renderer; do not advertise absent assets.
        from bbport_assets import fsr411_problem
        issue = fsr411_problem(assets, s['output_res'], int(s.get('runtime_ini', {}).get('preset', '1')))
        if issue:
            raise RuntimeError(tr('FSR 4.1.1: {}. Use tools/fsr4cap/build_assets.sh.').format(issue))
        s['fsr411_dir'] = str(assets)
    DATA.mkdir(parents=True, exist_ok=True, mode=0o700)
    generations = DATA / 'prepared'
    generations.mkdir(exist_ok=True)
    generation = uuid.uuid4().hex
    out = generations / generation
    out.mkdir(mode=0o700)
    try:
        source_game = game
        from world_assets import feature_layers
        mod_layers = feature_layers(game, out, change_appearance=s.get('change_appearance', False),
            rebirth=s.get('rebirth', False), rebirth_tool=ROOT / 'out/gpu/rebirth-script-tool') + mod_layers
        if mod_layers:
            game = mods.build_overlay(game, out, mod_layers)
            # Persist this generation's symlink view. Sources must remain in place until next setup.
            problem = game_check.problem(game)
            if problem:
                raise RuntimeError(game_check.explain(*problem, language=language()))
        user_for_backup = Path(s['user_dir']).expanduser() if s['user_dir'] else DATA / 'user'
        # The mod-set marker follows the published generation. A failed setup cannot
        # advance it and suppress a future backup while the previous profile is active.
        old_profile = read_json(CONFIG / 'game_profile.json', {})
        old_state = Path(old_profile.get('prepared', DATA / 'missing')) / 'mods-state.txt'
        staged_state = out / 'mods-state.txt'
        if old_state.is_file():
            shutil.copy2(old_state, staged_state)
        mods.backup_saves(user_for_backup / 'savedata', staged_state, [name for name, _ in mod_layers])
        texture_pack = game_check.texture_pack(game, out / 'texture-pack.json')
        s['large_heaps'] = bool(texture_pack)
        if texture_pack:
            check_memory_budget(s)
        ini = out / 'bbport.ini'
        ini_values = dict(s.get('runtime_ini', {}))
        from cachyborne_options import VOICE_GAME_CODES
        ini_values['game_voice_language'] = VOICE_GAME_CODES[s.get('voice_language', 'eng')]
        ini_values.update(upscaler=s['upscaler'], output_res='auto' if s.get('output_auto') else s['output_res'])
        ini_values.setdefault('live_resolution', '0')
        ini.write_text(''.join(f'{key}={value}\n' for key, value in ini_values.items()))
        for script in ('prepare.py', 'link_libc.py', 'link_modules.py', 'content_profile.py'):
            subprocess.run([sys.executable, str(ROOT / 'scripts' / script), str(game), '--out', str(out)],
                           cwd=ROOT, check=True, env=setup_env)
        fps = s['fps'] if s['fps'] in ('30', '60', '90') else 'uncap'
        patch_args = ['--large-heaps', '1'] if texture_pack else []
        if s['patches_dir']:
            patch_args += ['--patches-dir', str(Path(s['patches_dir']).expanduser())]
        if 'patch_selection' in s:
            selection_file = out / 'selected-patches.json'
            atomic_json(selection_file, s['patch_selection'])
            patch_args += ['--patches-config', str(selection_file)]
        elif s['patches_config']:
            patch_args += ['--patches-config', str(Path(s['patches_config']).expanduser())]
        subprocess.run([sys.executable, str(ROOT / 'scripts/patches.py'), '--out', str(out),
                        '--game-dir', str(game), '--fps', fps, '--settings', str(ini),
                        '--render-res', '' if str(ini_values['live_resolution']) == '1' else s['render_res'], '--output-res', s['output_res'], *patch_args], cwd=ROOT, check=True, env=setup_env)
        for name in ARTIFACTS:
            if not (out / name).is_file() or not (out / name).stat().st_size:
                raise RuntimeError(tr('Setup did not create {}').format(name))
        for name in INTERMEDIATES:
            (out / name).unlink(missing_ok=True)
        if setup_env.get('BB_GUEST_VRAM') in GRAPHICS_VRAM_MODES:
            validate_heap_patches((out / 'patches.bin').read_bytes(), s)
        user = Path(s.get('user_dir') or DATA / 'user').expanduser().resolve()
        user.mkdir(parents=True, exist_ok=True)
        CACHE.mkdir(parents=True, exist_ok=True, mode=0o700)
        prepare_online_settings(s, user)
        s['runtime_ini'] = ini_values
        profile = dict(version=1, generation=generation, game=str(game), image_sha256=image_hash,
                       source_game=str(source_game), prepared=str(out), probe=str(ROOT / 'out/bb-probe'), user=str(user),
                       cache=str(CACHE), settings=s)
        if s['ramdisk']:
            if s.get('auto_prune', True):
                try:
                    prune_old_ramdisk(RAM_ROOT, active_generation=generation, keep_active=True)
                except OSError:
                    pass
            stage(profile)
        publish_profile(profile)
        if s.get('auto_prune', True):
            try:
                prune_prepared_profiles(DATA / 'prepared', active_dir=out, keep=1)
                prune_old_ramdisk(RAM_ROOT, active_generation=generation, keep_active=bool(s['ramdisk']))
                purge_previous_config_caches(old_profile, profile, cache_dir=CACHE)
            except OSError:
                pass
    except BaseException:
        shutil.rmtree(out)
        raise
    print(f'Juego preparado: {game}', flush=True)
    return profile


def load_profile(path=None):
    profile = read_json(path or CONFIG / 'game_profile.json')
    if profile.get('version') != 1:
        raise RuntimeError(tr('Unsupported profile version; run setup again.'))
    if not (Path(profile['game']) / 'eboot.bin').is_file():
        raise RuntimeError(tr('Game directory unavailable; run setup if it has moved.'))
    if not os.access(profile['probe'], os.X_OK):
        raise RuntimeError(tr('bb-probe unavailable; build and run setup again.'))
    for name in ARTIFACTS:
        if not (Path(profile['prepared']) / name).is_file():
            raise RuntimeError(tr('Missing {}; run setup again.').format(name))
    return profile


def private_dir(path):
    """Do not follow shared /dev/shm symlinks or reuse someone else's tree."""
    try:
        path.mkdir(mode=0o700)
    except FileExistsError:
        pass
    info = path.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise RuntimeError(tr('Unsafe staging directory: {}').format(path))


def available_memory():
    return next(int(line.split()[1]) * 1024 for line in Path('/proc/meminfo').read_text().splitlines()
                if line.startswith('MemAvailable:'))


def stage(profile):
    start = time.monotonic()
    # User-specific root avoids collisions between sessions owned by different users.
    base = RAM_ROOT
    private_dir(base)
    if not all(c in '0123456789abcdef' for c in profile['generation']) or len(profile['generation']) != 32:
        raise RuntimeError(tr('Invalid staging generation'))
    target = base / profile['generation']
    private_dir(target)
    if not any(line.split()[1:3] == ['/dev/shm', 'tmpfs'] for line in Path('/proc/mounts').read_text().splitlines()):
        raise RuntimeError(tr('/dev/shm must be mounted as tmpfs.'))
    lock_fd = os.open(base / 'stage.lock', os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    with os.fdopen(lock_fd, 'w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        marker = target / '.cachyborne-complete'
        if marker.is_symlink():
            raise RuntimeError(tr('Unsafe staging marker'))
        if marker.is_file() and marker.read_text() == profile['game']:
            return target
        game = Path(profile['game'])
        # du -L follows the persistent setup mod view and includes linked subdirectories.
        size = int(subprocess.check_output(['du', '-sbL', '--', str(game)], text=True).split()[0])
        reserve = 8 * 1024**3
        available = available_memory()
        # Conservatively budget the entire copy even when a previous copy was interrupted.
        if shutil.disk_usage(base).free < size + 1024**3 or available < size + reserve:
            raise RuntimeError(tr('Insufficient tmpfs/RAM space for {:.1f} GiB; keep 8 GiB free.').format(size / 1024**3))
        print(f'Precargando {size / 1024**3:.1f} GiB en {target}…', flush=True)
        subprocess.run(['rsync', '-rltL', '--delete', '--info=progress2', '--', str(game) + '/', str(target) + '/'], check=True)
        marker.write_text(profile['game'])
        print(f'RAM lista: {time.monotonic() - start:.1f} s', flush=True)
    return target


def launch_command(profile, app0=None, extra=(), base_env=None):
    s = profile['settings']
    validate_settings(s)
    env = (os.environ if base_env is None else base_env).copy()
    env.update(s.get('runtime_env', {}))
    env.update(graphics_vram_environment(s, env))
    for key in RETIRED_ENV:
        env.pop(key, None)
    out = Path(profile['prepared'])
    direct_mb = str(direct_memory_mb(s))
    values = dict(BB_CONFIG=str(out / 'bbport.ini'), BB_GPU_USER_DIR=profile['user'],
                  BB_CHANGE_APPEARANCE='1' if s.get('change_appearance', False) else '0',
                  BB_REBIRTH='1' if s.get('rebirth', False) else '0',
                  BB_MESSENGER_GIFTS='1' if s.get('messenger_gifts', False) else '0',
                  MESA_SHADER_CACHE_DIR=str(Path(profile['cache']) / 'mesa'), MESA_SHADER_CACHE_MAX_SIZE='4G',
                  BB_CPU_PINNING='1' if s['pinning'] else '0', BB_P_CPUS=s['p_cpus'], BB_E_CPUS=s['e_cpus'],
                  BB_RENDER_RES=s['render_res'], BB_OUTPUT_RES=s['output_res'],
                  BB_FULLSCREEN='1' if s['fullscreen'] else '0', BB_HDR='1' if s['hdr'] else '0', BB_PRESENT_MODE={'fiforelaxed': 'FifoRelaxed'}.get(s['present_mode'], s['present_mode'].capitalize()),
                  BB_FPS=s['fps'] if s['fps'] in ('30', '60', '90') else 'uncap', BB_FPS_LIMIT=str(s.get('fps_limit') or ('0' if s['fps'] == 'uncap' else s['fps'])),
                  # Dynamic hooks pace simulation; asynchronous guest flips avoid a second 60/120 Hz clock.
                  BB_FRAME_HOOKS='1', BB_VBLANK_HZ='60' if s['fps'] == '30' else '1000', BB_DMEM_MB=direct_mb,
                  BB_DMEM_EXTRA_MB='256', BB_RENDER_RESOURCE_CACHE_MB='256', BB_MEMORY_WILLNEED='0', BB_ASYNC_PIPELINE_THREADS='2',
                  BB_LAYER_MEMORY='1',
                  BB_ASYNC_SUBMIT='1', BB_VK_RECORD_THREADS='3',
                  BB_VOICE_LANGUAGE=s.get('voice_language', 'eng'),
                  BB_LANGUAGE=str(s.get('original_settings', {}).get('language', '20')), BB_MENU_LANGUAGE='es',
                  BB_ICON_BMP=str(ROOT / 'assets/icons/cachyborne.bmp'), SDL_APP_ID='cachyborne-play',
                  BB_COPY_GPU_BUFFERS='1', BB_GPU_WRITE_TWINS='1', BB_GPU_WRITE_TWINS_MAX='65536',
                  BB_AUDIO='auto' if s['audio'] else 'none', BB_GAMEPAD=s['gamepad'])
    # Accepted fixed-60 policy: keep a stable flip phase and let the retail
    # pacer sleep. Other caps retain their policy; explicit environment wins.
    if (env.get('BB_FPS',values['BB_FPS']) == '60' and
        env.get('BB_FPS_LIMIT',values['BB_FPS_LIMIT']) == '60' and
        env.get('BB_FRAME_HOOKS',values['BB_FRAME_HOOKS']) == '1'):
        values.update(NATIVE_60_ENV)
    if str(s.get('runtime_ini', {}).get('live_resolution', '0')) == '1':
        values['BB_RENDER_RES'] = values['BB_OUTPUT_RES'] = ''
    aniso = str(s.get('aniso', '16'))
    if aniso != '16':
        values['BB_ANISO'] = aniso
    pipe_rest = str(s.get('pipe_rest', 'auto'))
    if pipe_rest != 'auto':
        values['BB_PIPE_REST'] = pipe_rest
    if not s.get('cache_read_ahead', True):
        values['BB_CACHE_READ_AHEAD'] = '0'
    values['BB_SHADER_GAME_DIR'] = str(app0 or profile['game'])
    for key, var, filename in (('shader_recipes', 'BB_SHADER_RECIPES', 'shader_recipes.bin'), ('image_shapes', 'BB_IMAGE_SHAPES', 'image_shapes.txt')):
        seed = s.get(key) or ROOT / filename
        if s.get(key) or Path(seed).is_file():
            values[var] = str(Path(seed).expanduser().resolve())
    if s.get('output_auto'):
        values['BB_MONITOR_SIZE'] = s['output_res']
    if s['fsr411_dir']:
        values['BB_FSR411_DIR'] = s['fsr411_dir']
    if s['radv']:
        radv_env = dict(AMD_VULKAN_ICD='RADV', RADV_PERFTEST='sam',
                        VK_LOADER_LAYERS_DISABLE='' if env.get('MANGOHUD') == '1' else '~implicit~')
        if aniso != '0':
            radv_env['RADV_TEX_ANISO'] = aniso
        values.update(radv_env)
        for name in ('radeon_icd.x86_64.json', 'radeon_icd.json'):
            icd = Path('/usr/share/vulkan/icd.d') / name
            if icd.is_file():
                values['VK_DRIVER_FILES'] = str(icd)
                break
    for key, value in values.items():
        env.setdefault(key, value)
    # Generation paths, CPU switches and the altar's paired asset/runtime choice
    # must follow the validated profile.
    for key in ('BB_CONFIG', 'BB_GPU_USER_DIR', 'BB_CPU_PINNING', 'BB_P_CPUS', 'BB_E_CPUS', 'BB_RENDER_RES', 'BB_OUTPUT_RES', 'BB_DMEM_MB', 'BB_REBIRTH'):
        env[key] = values[key]
    command = [profile['probe'], str(out / 'boot-linked.bin'), '--content-profile', str(out / 'content.bin'),
               '--patches', str(out / 'patches.bin'), '--app0', str(app0 or profile['game']),
               '--user', profile['user'], '--timeout', '0', *extra]
    if s['gamemode']:
        command = ['gamemoderun', *command]
    if s['gamescope']:
        wrapper = ['gamescope', '-W', str(s['width']), '-H', str(s['height'])]
        if s['fullscreen']:
            wrapper += ['-f']
        if s['hdr']:
            wrapper += ['--hdr-enabled']
        if s['vrr']:
            wrapper += ['--adaptive-sync']
        if s['gamescope_fsr']:
            wrapper += ['-F', 'fsr']
        command = [*wrapper, '--', *command]
    return command, env


def publish_profile(profile):
    """Publish one symlink last: JSON and shell launch plan always name one generation."""
    out = Path(profile['prepared'])
    atomic_json(out / 'game_profile.json', profile)
    command, env = launch_command(profile, base_env={})
    quote = shlex.quote
    fixed = {'BB_CONFIG', 'BB_GPU_USER_DIR', 'BB_CPU_PINNING', 'BB_P_CPUS', 'BB_E_CPUS',
             'BB_RENDER_RES', 'BB_OUTPUT_RES', 'BB_DMEM_MB'}
    if env.get('BB_GUEST_VRAM') in GRAPHICS_VRAM_MODES:
        fixed.update({'BB_GUEST_VRAM', 'BB_GUEST_VRAM_RANGES', 'BB_GUEST_MEMORY',
                      'BB_GUEST_LAZY', 'BB_LAYER_MEMORY', 'BB_DMEM_EXTRA_MB',
                      'BB_RENDER_RESOURCE_CACHE_MB'})
    lines = ['# Generated by cachyborne-setup. Source only from the prepared profile.',
             'set -euo pipefail']
    # The JSON path is immutable, even if another setup publishes while we start.
    diagnostic = ['python3', str(ROOT / 'launcher/cachyborne.py'), 'launch', '--profile', str(out / 'game_profile.json')]
    lines += ['if [[ ${1:-} == --dry-run || ${1:-} == --stage || ${1:-} == --help ]]; then',
              '    exec ' + shlex.join(diagnostic) + ' "$@"', 'fi']
    for name in ARTIFACTS:
        lines += ['[[ -s ' + quote(str(out / name)) + ' ]] || { echo "Missing prepared artifact; run setup." >&2; exit 1; }']
    lines += ['[[ -x ' + quote(profile['probe']) + ' && -f ' + quote(str(Path(profile['game']) / 'eboot.bin')) +
              ' ]] || { echo "Game/probe unavailable; run setup." >&2; exit 1; }']
    for key, value in env.items():
        assignment = 'export ' + key + '=' + quote(value)
        lines += [assignment if key in fixed else 'if [[ ! -v ' + key + ' ]]; then ' + assignment + '; fi']
    for key, tool in (('gamemode', 'gamemoderun'), ('gamescope', 'gamescope')):
        if profile['settings'][key]:
            lines += ['command -v ' + tool + ' >/dev/null || { echo "Missing ' + tool + '" >&2; exit 1; }']
    scheduler = profile['settings']['scheduler']
    if scheduler != 'current':
        lines += ['active_scheduler=',
                  'if [[ -r /sys/kernel/sched_ext/root/ops ]]; then IFS= read -r active_scheduler < /sys/kernel/sched_ext/root/ops || true; fi',
                  '[[ $active_scheduler == *' + quote(scheduler.removeprefix('scx_')) + '* ]] || { echo "Required sched-ext scheduler is not active." >&2; exit 1; }']
    if profile['settings']['ramdisk']:
        target = RAM_ROOT / profile['generation']
        marker = target / '.cachyborne-complete'
        lines += ['ram_source=',
                  'if [[ -O ' + quote(str(RAM_ROOT)) + ' && ! -L ' + quote(str(RAM_ROOT)) + ' && -O ' + quote(str(target)) + ' && ! -L ' + quote(str(target)) + ' && -f ' + quote(str(marker)) + ' && ! -L ' + quote(str(marker)) + ' ]]; then IFS= read -r ram_source < ' + quote(str(marker)) + ' || true; fi',
                  'if [[ $ram_source != ' + quote(profile['game']) + ' ]]; then',
                  '    ' + shlex.join(diagnostic + ['--stage']), 'fi']
        # Change only the app0 argument, not any arbitrary equal path in a wrapper.
        command[command.index('--app0') + 1] = str(target)
    gtt_budget, gtt_file = amd_gtt_budget()
    if env.get('BB_GUEST_VRAM') in GRAPHICS_VRAM_MODES:
        # Use the identical live Vulkan + GTT checks for shell and Python launches.
        lines += [shlex.join(diagnostic + ['--check-memory'])]
    elif gtt_budget:
        required = (direct_memory_mb(profile['settings']) + 256 + 512) * 1024**2
        lines += ['if [[ ${BB_PC_MODEL:-1} != 0 && ${BB_GUEST_IN_PLACE:-1} != 0 && -r ' + quote(str(gtt_file)) + ' ]]; then',
                  '    gtt_budget=',
                  '    IFS= read -r gtt_budget < ' + quote(str(gtt_file)) + ' || true',
                  '    [[ $gtt_budget =~ ^[0-9]+$ && $gtt_budget -ge ' + str(required) + ' ]] || { echo "Insufficient AMD GTT budget; use 1916x1078 internal resolution and run setup." >&2; exit 1; }',
                  'fi']
    lines += shell_logging_lines(profile)
    lines += ['cd -- ' + quote(str(ROOT)), '[[ ${1:-} != -- ]] || shift', 'exec ' + shlex.join(command) + ' "$@"']
    (out / 'launch.sh').write_text('\n'.join(lines) + '\n')
    CONFIG.mkdir(parents=True, exist_ok=True, mode=0o700)
    temporary = CONFIG / ('.game-profile-' + uuid.uuid4().hex)
    try:
        temporary.symlink_to(out / 'game_profile.json')
        os.replace(temporary, CONFIG / 'game_profile.json')
    finally:
        temporary.unlink(missing_ok=True)


def check_runtime_requirements(profile):
    s = profile['settings']
    check_memory_budget(s)
    if (os.environ | s.get('runtime_env', {})).get('BB_GUEST_VRAM') in GRAPHICS_VRAM_MODES:
        validate_heap_patches((Path(profile['prepared']) / 'patches.bin').read_bytes(), s)
    for key, tool in (('gamemode', 'gamemoderun'), ('gamescope', 'gamescope')):
        if s[key] and not shutil.which(tool):
            raise RuntimeError(tr('Missing optional wrapper: {}').format(tool))
    scheduler = s['scheduler']
    if scheduler != 'current':
        active = Path('/sys/kernel/sched_ext/root/ops')
        if not active.exists() or scheduler.removeprefix('scx_') not in active.read_text():
            raise RuntimeError(tr('Enable {} through CachyOS scx-manager first, or select current scheduler.').format(scheduler))


def icon_path(configuration=False):
    data_home = Path(os.environ.get('XDG_DATA_HOME', Path.home() / '.local/share'))
    name = 'cachyborne-settings' if configuration else 'cachyborne'
    return data_home / f'icons/hicolor/512x512/apps/{name}.png'


def install_bundled_icon():
    """Install both original Sweet Purple icons offline, replacing each file atomically."""
    for configuration in (False, True):
        path = icon_path(configuration)
        path.parent.mkdir(parents=True, exist_ok=True)
        fd, temporary = tempfile.mkstemp(dir=path.parent, prefix='.cachyborne-icon-')
        try:
            with os.fdopen(fd, 'wb') as stream:
                stream.write((ROOT / 'assets/icons' / path.name).read_bytes())
            os.chmod(temporary, 0o644)
            os.replace(temporary, path)
        finally:
            Path(temporary).unlink(missing_ok=True)
        scalable = path.parents[2] / 'scalable/apps' / path.with_suffix('.svg').name
        scalable.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / 'assets/icons' / scalable.name, scalable)
    return icon_path()


def download_desktop_icon():
    """Download official artwork for the user's local shortcuts; never bundle it."""
    import urllib.request
    request = urllib.request.Request(ICON_URL.split('?', 1)[0], headers={'User-Agent': 'Cachyborne/1.0'})
    with urllib.request.urlopen(request, timeout=20) as response:
        data = response.read(5 * 1024**2 + 1)
    # Sony's CDN may serve JPEG even when the source URL ends in .png.
    if len(data) > 5 * 1024**2 or not (data.startswith(b'\x89PNG\r\n\x1a\n') or data.startswith(b'\xff\xd8\xff')):
        raise ValueError(tr('Invalid downloaded icon: expected a PNG or JPEG up to 5 MiB.'))
    import gi
    gi.require_version('GdkPixbuf', '2.0')
    from gi.repository import GdkPixbuf, GLib
    try:
        loader = GdkPixbuf.PixbufLoader.new()
        loader.write(data)
        loader.close()
        pixbuf = loader.get_pixbuf()
        if pixbuf is None:
            raise ValueError(tr('Downloaded icon has no image data.'))
        # Contain the source instead of asking the CDN to stretch its dimensions.
        ratio = min(512 / pixbuf.get_width(), 512 / pixbuf.get_height())
        width, height = max(1, round(pixbuf.get_width() * ratio)), max(1, round(pixbuf.get_height() * ratio))
        scaled = pixbuf.scale_simple(width, height, GdkPixbuf.InterpType.HYPER)
        square = GdkPixbuf.Pixbuf.new(GdkPixbuf.Colorspace.RGB, True, 8, 512, 512)
        square.fill(0x101018ff)
        scaled.copy_area(0, 0, width, height, square, (512 - width) // 2, (512 - height) // 2)
        success, data = square.save_to_bufferv('png', [], [])
        if not success:
            raise ValueError(tr('Could not encode the desktop icon.'))
    except GLib.Error as error:
        raise ValueError(tr('Invalid downloaded image: {}').format(error)) from error
    path = icon_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(dir=path.parent, prefix='.cachyborne-icon-')
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(data)
        os.chmod(temporary, 0o644)
        os.replace(temporary, path)
    finally:
        Path(temporary).unlink(missing_ok=True)
    return path


def desktop_value(value):
    return str(value).replace('\\', '\\\\').replace('\n', '\\n').replace('\r', '\\r').replace('\t', '\\t')


def desktop_exec(executable):
    # First escape the quoted Exec argument, then escape the desktop key's value.
    argument = str(executable).replace('\\', '\\\\').replace('"', '\\"').replace('`', '\\`').replace('$', '\\$').replace('%', '%%')
    return desktop_value('"' + argument + '"')


def desktop(on_desktop=False, configuration=False):
    directory = Path(os.environ.get('XDG_DATA_HOME', Path.home() / '.local/share')) / 'applications'
    if on_desktop:
        if shutil.which('xdg-user-dir'):
            location = subprocess.check_output(['xdg-user-dir', 'DESKTOP'], text=True).strip()
            if not location or not Path(location).is_absolute():
                raise ValueError(tr('Invalid XDG desktop directory'))
            directory = Path(location)
        else:
            directory = Path.home() / 'Desktop'
    directory.mkdir(parents=True, exist_ok=True)
    executable = ROOT / ('cachyborne-gui' if configuration else 'cachyborne-launch.sh')
    path = directory / ('cachyborne.desktop' if configuration else 'cachyborne-play.desktop')
    name = 'Cachyborne — Configuración' if configuration else 'Bloodborne — Cachyborne'
    installed_icon = icon_path(configuration)
    icon = str(installed_icon) if installed_icon.is_file() else str(ROOT / 'assets/icons' / installed_icon.name)
    categories = 'Settings;' if configuration else 'Game;'
    path.write_text('[Desktop Entry]\nType=Application\n' +
                    f'Name={name}\nExec={desktop_exec(executable)}\nIcon={desktop_value(icon)}\n' +
                    f'Terminal=false\nCategories={categories}\nStartupNotify=true\n' +
                    f'StartupWMClass={"org.cachyborne.Preferences" if configuration else "cachyborne-play"}\n')
    path.chmod(0o755)
    print(path)
    return path


def install_shortcuts(on_desktop=False, download_icon=False):
    if not download_icon:
        install_bundled_icon()
    if download_icon:
        try:
            download_desktop_icon()
        except (OSError, ValueError, ImportError) as error:
            print(f'Cachyborne: icon download failed; keeping the existing icon: {error}', file=sys.stderr)
    entries = [desktop(configuration=config) for config in (False, True)]
    if on_desktop:
        entries += [desktop(on_desktop=True, configuration=config) for config in (False, True)]
    return entries


def cancellable_setup(game, settings):
    import signal
    def interrupted(*_):
        raise KeyboardInterrupt
    previous = signal.signal(signal.SIGTERM, interrupted)
    try:
        return setup(game, settings)
    finally:
        signal.signal(signal.SIGTERM, previous)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='action', required=True)
    prepare = commands.add_parser('setup')
    prepare.add_argument('game', nargs='?')
    prepare.add_argument('--gui', action='store_true')
    prepare.add_argument('--performance-profile', choices=['144', '90', '60'])
    prepare.add_argument('--fps', choices=['30', '60', '90', '120', '144', '165', 'uncap'])
    prepare.add_argument('--upscaler', choices=['off', 'fsr3', 'fsr4', 'fsr411', 'taa', 'dlss', 'fsr1'])
    from cachyborne_options import VOICE_LANGUAGES
    prepare.add_argument('--voice-language', choices=list(dict(VOICE_LANGUAGES)))
    for key in ('render-res', 'output-res', 'fsr411-dir', 'mods-dir', 'mods-config', 'patches-dir', 'patches-config'):
        prepare.add_argument('--' + key)
    for key in ('ramdisk', 'gamemode', 'gamescope', 'pinning', 'change-appearance', 'rebirth', 'messenger-gifts'):
        prepare.add_argument('--' + key, action=argparse.BooleanOptionalAction, default=None)
    launch = commands.add_parser('launch')
    launch.add_argument('--profile', type=Path, help=argparse.SUPPRESS)
    launch.add_argument('--dry-run', action='store_true')
    launch.add_argument('--check-memory', action='store_true', help=argparse.SUPPRESS)
    launch.add_argument('--stage', action='store_true', help='Preload RAM only; do not start the game')
    launch.add_argument('probe_args', nargs=argparse.REMAINDER)
    shortcut = commands.add_parser('desktop')
    shortcut.add_argument('--download-icon', action='store_true', help='Download official Bloodborne artwork for local shortcuts')
    shortcut.add_argument('--desktop', action='store_true', help='Also copy the shortcut to the XDG desktop directory')
    clean = commands.add_parser('clean')
    clean.add_argument('--all-logs', action='store_true', help='Remove all session log files')
    clean.add_argument('--no-dist', action='store_true', help='Keep superseded release tarballs in dist/')
    clean.add_argument('--json', action='store_true', help='Emit machine-readable cleanup summary')
    args = parser.parse_args(argv)
    try:
        if args.action == 'setup':
            if args.gui:
                os.execv(sys.executable, [sys.executable, str(ROOT / 'launcher/cachyborne_gui.py'), '--setup'])
            if not args.game:
                parser.error('setup requires GAME_DIR or --gui')
            settings = preferences()
            settings.update({k: v for k, v in vars(args).items() if k in DEFAULTS and v is not None})
            if args.performance_profile:
                settings = performance_settings(settings, args.performance_profile)
            cancellable_setup(args.game, settings)
        elif args.action == 'clean':
            report = reclaim_disk_space(preferences(), keep_logs=0 if args.all_logs else 3, prune_dist=not args.no_dist)
            if args.json:
                print(json.dumps(report, indent=2))
            else:
                print(f"Espacio liberado: {report['freed_bytes'] / 1024**2:.1f} MiB")
        elif args.action == 'desktop':
            install_shortcuts(on_desktop=args.desktop, download_icon=args.download_icon)
        else:
            profile = load_profile(args.profile)
            if args.check_memory:
                check_memory_budget(profile['settings'])
                if (os.environ | profile['settings'].get('runtime_env', {})).get('BB_GUEST_VRAM') in GRAPHICS_VRAM_MODES:
                    validate_heap_patches((Path(profile['prepared']) / 'patches.bin').read_bytes(), profile['settings'])
                return 0
            app0 = profile['game']
            if args.stage or (profile['settings']['ramdisk'] and not args.dry_run):
                app0 = stage(profile)
            if args.stage:
                return 0
            extra = args.probe_args
            if extra[:1] == ['--']:
                extra = extra[1:]
            command, env = launch_command(profile, app0, extra)
            if args.dry_run:
                print(json.dumps(dict(command=command, environment=public_environment(env)), indent=2))
                return 0
            check_runtime_requirements(profile)
            configure_logging(profile, env)
            os.chdir(ROOT)
            os.execvpe(command[0], command, env)
    except KeyboardInterrupt:
        print('Cachyborne: preparación cancelada; perfil anterior conservado.', file=sys.stderr)
        return 130
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f'Cachyborne: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
