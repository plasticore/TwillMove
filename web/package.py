"""Assemble a local Twill Move web bundle. No network, uploader or public destination."""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / 'build'
PDF = 'Twill-Move-Cheat-Sheet.pdf'


def error(msg):
    raise SystemExit(msg)


def web_app(web, out, standalone):
    def artifact(suffix):
        p = web / ('twill-move.' + suffix)
        if not p.is_file() or p.is_symlink():
            error(f'Missing Twill Move artifact: {p}. Build the fork with Emscripten first.')
        return p

    source, js, wasm = [artifact(s) for s in ('html', 'js', 'wasm')]
    html = source.read_text(encoding='utf-8')
    script = js.read_bytes()
    if b'twillMovePersist' not in script or b'/twill-move' not in script:
        error('Not a Twill Move loader with fork-isolated storage.')
    with wasm.open('rb') as f:
        if f.read(8) != b'\x00asm\x01\x00\x00\x00':
            error('Invalid WebAssembly module.')
    # Include the generated files, not just HEAD: different build flags and
    # uncommitted edits must not reuse the same browser cache key.
    digest = hashlib.sha256()
    for file in (source, js, wasm):
        with file.open('rb') as f:
            for block in iter(lambda: f.read(1 << 18), b''):
                digest.update(block)
    stamp = digest.hexdigest()[:16]
    if html.count('@TWILL_BUILD@') != 1:
        error('Missing or ambiguous version stamp in fork web shell.')
    html = html.replace('@TWILL_BUILD@', stamp)
    # Emscripten may quote or minify/unquote src. Replace just the script
    # element, not a comment, inline script or an unrelated third-party URL.
    html, count = re.subn(r'''(<script\b[^>]*?\bsrc\s*=\s*)(["']?)(?:\./)?twill-move\.js\2(?=[\s>])''',
                          lambda m: m[1] + '"twill-move.js?v=' + stamp + '"', html,
                          flags=re.IGNORECASE)
    if count != 1:
        error(f'Expected one loader script in the generated shell; found {count}.')
    if standalone:
        # The standalone zip is usable on a local origin; it never links to
        # an upstream or guessed fork site. Keep icons/fonts beside the app.
        html = html.replace('../fonts/', 'fonts/')
        html = re.sub(r'''(href\s*=\s*)(["']?)\.\./(favicon\.(?:png|svg)|apple-touch-icon\.png)\2''',
                      lambda m: m[1] + '"' + m[3] + '"', html)
        html = re.sub(r'''(<a\b[^>]*?href\s*=\s*)(["']?)\.\./\2(?=[\s>])''',
                      lambda m: m[1] + '"./"', html)
    out.mkdir(parents=True, exist_ok=True)
    (out / 'index.html').write_text(html, encoding='utf-8')
    for file in (js, wasm):
        shutil.copyfile(file, out / file.name)
    return stamp


def support(out):
    fonts = out / 'fonts'
    fonts.mkdir()
    for source, dest in [
        ('barlow-condensed/BarlowCondensed-Bold.ttf', 'BarlowCondensed-Bold.ttf'),
        ('barlow-condensed/BarlowCondensed-SemiBold.ttf', 'BarlowCondensed-SemiBold.ttf'),
        ('inter/Inter-Regular.ttf', 'Inter-Regular.ttf'),
        ('inter/Inter-SemiBold.ttf', 'Inter-SemiBold.ttf'),
        ('barlow-condensed/OFL.txt', 'LICENSE-Barlow-Condensed.txt'),
        ('inter/LICENSE.txt', 'LICENSE-Inter.txt'),
    ]:
        shutil.copyfile(ROOT / 'third_party/fonts' / source, fonts / dest)
    for icon in ('favicon.png', 'favicon.svg', 'apple-touch-icon.png'):
        shutil.copyfile(ROOT / 'site' / icon, out / icon)
    subprocess.run([str(ROOT / 'tools/copy-licenses.sh'), str(out / 'licenses')], check=True)


def include_cheatsheet(stage):
    # Never archive arbitrary files, external symlinks or an entire browser
    # profile somebody may have left in a generated directory.
    src = BUILD / 'twill-move-cheatsheet'
    if not (src / 'index.html').is_file() or not (src / PDF).is_file():
        if os.environ.get('TWILL_REQUIRE_CHEATSHEET') == '1':
            error('First run tools/make-cheatsheet.sh to build the required fork PDF.')
        return False
    files = ['index.html', PDF, 'favicon.png',
             *(f'screens/{s}.png' for s in ('arrange', 'kit', 'mix', 'roll', 'synth')),
             *(f'fonts/{s}' for s in ('BarlowCondensed-Bold.ttf', 'BarlowCondensed-SemiBold.ttf',
               'Inter-Regular.ttf', 'Inter-SemiBold.ttf', 'LICENSE-Barlow-Condensed.txt', 'LICENSE-Inter.txt'))]
    if src.is_symlink() or not (src / '.twill-move-generated-cheatsheet').is_file():
        error('Refusing an unowned or symlinked quick reference.')
    for name in files:
        file = src / name
        if file.resolve() != file or not file.is_file() or file.stat().st_nlink != 1:
            error(f'Invalid quick-reference asset: {file}')
        dest = stage / 'cheatsheet' / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(file, dest)
    return True


def main():
    if len(sys.argv) not in (2, 3) or sys.argv[1] not in ('site', 'standalone'):
        error('Usage: tools/make-{site,itch}.sh [web build directory]')
    standalone = sys.argv[1] == 'standalone'
    web = Path(sys.argv[2]) if len(sys.argv) == 3 else BUILD / 'twill-move-web'
    version = (ROOT / 'TWILL_MOVE_VERSION').read_text().strip()
    if not re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+', version):
        error('Invalid fork TWILL_MOVE_VERSION.')
    if BUILD.is_symlink():
        error('Refusing to stage through a symlinked build directory.')
    BUILD.mkdir(exist_ok=True)
    dest = BUILD / ('twill-move-web-itch.zip' if standalone else 'twill-move-site')
    if dest.is_symlink():
        error(f'Refusing to replace symlink: {dest}')
    with tempfile.TemporaryDirectory(dir=BUILD, prefix='.twill-move-web-') as tmp:
        stage = Path(tmp) / 'site'
        stage.mkdir()
        stamp = web_app(web, stage if standalone else stage / 'play', standalone)
        support(stage)
        if standalone:
            # The local zip has index.html at its root; no public upload step.
            bundle = Path(tmp) / dest.name
            with zipfile.ZipFile(bundle, 'w', zipfile.ZIP_DEFLATED) as archive:
                for f in sorted(stage.rglob('*')):
                    if f.is_file():
                        archive.write(f, f.relative_to(stage).as_posix())
            bundle.replace(dest)
        else:
            source = ROOT / 'site'
            for file in ('site.js', 'logo.js', 'style.css'):
                shutil.copyfile(source / file, stage / file)
            shutil.copytree(source / 'images/screens', stage / 'images/screens')
            index = (source / 'index.html').read_text().replace('@VERSION@', version)
            if not include_cheatsheet(stage):
                index = re.sub(r'<p\b[^>]*\bdata-optional-cheatsheet\b[^>]*>.*?</p>',
                               '', index, flags=re.DOTALL)
            (stage / 'index.html').write_text(index, encoding='utf-8')
            marker = '.twill-move-generated-site'
            (stage / marker).write_text('Generated by web/package.py\n')
            old = Path(tmp) / 'previous'
            if dest.exists():
                if not (dest / marker).is_file() or (dest / marker).is_symlink():
                    error(f'Refusing to replace unrelated output: {dest}')
                dest.rename(old)
            try:
                stage.rename(dest)
            except OSError:
                if old.exists():
                    old.rename(dest)
                raise
    print(f'Built {dest} (Twill Move {version}, content {stamp}); not published.')


if __name__ == '__main__':
    main()
