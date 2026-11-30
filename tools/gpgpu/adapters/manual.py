"""ManualSite on Zensical: the user manual, built to static HTML or served while it is written.

Zensical writes the site and its cache inside the folder of its configuration file. So the
configuration and the pages are copied from docs/ to <paths.build.root>/docs/, and Zensical
runs on that copy: everything it generates stays under the build folder.
"""
from __future__ import annotations

import fcntl
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
import tomllib
from collections.abc import Iterator, Sequence
from functools import partial
from html.parser import HTMLParser
from importlib.metadata import version
from pathlib import Path, PurePosixPath
from typing import Any
from urllib.parse import unquote, urlsplit

from pydantic import Field

from gpgpu.api import GpgpuError, Step

from .config import Config, Section

_ANSI = re.compile(r"\x1b\[[0-9;]*m")
_SERVER_SECONDS = 10  # for the server to answer, or to exit
_MIRROR_SECONDS = 0.5  # how often the server's copy catches up with edits
_STATE = "server"  # in the build folder of the manual, beside the copy: the server's lock and log


class _Site(Section):
    config: str
    host: str
    port: int = Field(ge=1, le=65535)


def _copy(source: Path, target: Path) -> bool:
    """Copy one file unless the target has its size and time already. Return whether it copied."""
    status = source.stat()
    try:
        current = target.stat()
        if current.st_size == status.st_size and current.st_mtime_ns == status.st_mtime_ns:
            return False
    except FileNotFoundError:
        pass
    if target.is_dir() and not target.is_symlink():
        shutil.rmtree(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)  # with its time, so the next pass skips it
    return True


def mirror(sources: Path, stage: Path, names: Sequence[str]) -> bool:
    """Make each file or folder *name* of *stage* a copy of the one in *sources*, removing what
    *sources* no longer has. Nothing else in *stage* is touched. Return whether anything changed."""
    changed = False
    for name in names:
        source, target = sources / name, stage / name
        if source.is_file():
            changed |= _copy(source, target)
            continue
        wanted = {path.relative_to(source) for path in source.rglob("*") if path.is_file()}
        if target.is_file() or target.is_symlink():
            target.unlink()
        if target.is_dir():
            for path in sorted(target.rglob("*"), reverse=True):  # files before their folders
                relative = path.relative_to(target)
                if path.is_dir() and not path.is_symlink():
                    if not (source / relative).is_dir():
                        shutil.rmtree(path)
                        changed = True
                elif relative not in wanted:
                    path.unlink()
                    changed = True
        for relative in sorted(wanted):
            changed |= _copy(source / relative, target / relative)
    return changed


def _mirror_and_serve(sources: Path, stage: Path, names: Sequence[str], command: Sequence[str]) -> int:
    """The background server: keep the copy up to date while Zensical serves it."""
    mirror(sources, stage, names)
    server = subprocess.Popen(command, cwd=stage)
    try:
        while server.poll() is None:
            mirror(sources, stage, names)
            time.sleep(_MIRROR_SECONDS)
    finally:
        if server.poll() is None:
            server.terminate()
    return server.wait()


def _relative(value: Any, key: str, file: Path) -> str:
    """A setting of the site that must name a path inside the folder of its configuration."""
    path = PurePosixPath(value) if isinstance(value, str) and value else None
    if path is None or path.is_absolute() or ".." in path.parts or path == PurePosixPath("."):
        raise GpgpuError(f"{key} in {file} must be a folder below {file.parent}, not {value!r}")
    return path.as_posix()


def _nav_pages(nav: Any) -> Iterator[str]:
    """Every local page that the navigation names, in order."""
    if isinstance(nav, str):
        if not urlsplit(nav).scheme:
            yield nav
    elif isinstance(nav, dict):
        for entry in nav.values():
            yield from _nav_pages(entry)
    else:
        for entry in nav or ():
            yield from _nav_pages(entry)


def navigation_problems(docs: Path, nav: Any) -> list[str]:
    """Pages the navigation leaves out, names twice or names without a file: Zensical accepts all three."""
    named = list(_nav_pages(nav))
    written = {path.relative_to(docs).as_posix() for path in docs.rglob("*.md")}
    return [*(f"{page}: not in the navigation" for page in sorted(written - set(named))),
            *(f"{page}: in the navigation, but there is no such page" for page in sorted(set(named) - written)),
            *(f"{page}: in the navigation more than once" for page in sorted({page for page in named if named.count(page) > 1}))]


class _Targets(HTMLParser):
    def __init__(self) -> None:
        super().__init__()
        self.found: list[str] = []

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        self.found += [value for name, value in attrs if name in ("href", "src") and value]


def broken_targets(site: Path, base: str = "/") -> list[str]:
    """Local links, images, styles and scripts of the built pages that lead to no file.

    `base` is the path of site_url, where the site is served: absolute targets start with it.
    """
    base = f"/{base.strip('/')}/".replace("//", "/")
    problems = []
    for page in sorted(site.rglob("*.html")):
        parser = _Targets()
        parser.feed(page.read_text(encoding="utf-8"))
        for target in dict.fromkeys(parser.found):
            parts = urlsplit(target)
            if parts.scheme or parts.netloc or not parts.path:
                continue
            path = unquote(parts.path)
            if path.startswith("/") and not f"{path}/".startswith(base):
                file = None  # outside the site
            else:
                file = site / path.removeprefix(base[:-1]).lstrip("/") if path.startswith("/") else page.parent / path
            if file is None or not (file / "index.html" if file.is_dir() else file).is_file():
                problems.append(f"{page.relative_to(site).as_posix()}: {target} leads to no file")
    return problems


def _report(problems: list[str]) -> None:
    if problems:
        print("\n".join(problems))
        raise RuntimeError(f"The manual has {len(problems)} problem(s), listed above")


def _build(command: list[str], sources: Path, stage: Path, names: Sequence[str], docs: Path, nav: Any,
           site: Path, base: str) -> None:
    _report(navigation_problems(docs, nav))
    mirror(sources, stage, names)
    if site.exists():
        shutil.rmtree(site)  # pages that were renamed or removed
    result = subprocess.run(command, cwd=stage, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    output = _ANSI.sub("", result.stdout)
    print(output.partition("Traceback (most recent call last)")[0].rstrip())
    if result.returncode:
        raise RuntimeError("Zensical rejected the manual, see above")
    _report(broken_targets(site, base))
    print(f"Built the manual in {site}")


def _answers(host: str, port: int) -> bool:
    try:
        socket.create_connection((host, port), timeout=1).close()
    except OSError:
        return False
    return True


def _server(state: Path) -> tuple[int, str] | None:
    """The process and the address of the running server. It holds a lock on *state* for as long as it lives."""
    if not state.is_file():
        return None
    with state.open("r+") as stream:
        try:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            process, address = stream.read().split()
            return int(process), address
    return None


def _serve(command: list[str], root: Path, state: Path, host: str, port: int) -> None:
    """Start the server in its own session and return once it answers."""
    running = _server(state)
    if running:
        print(f"Already serving the manual at {running[1]}", flush=True)
        return
    if _answers(host, port):
        raise RuntimeError(f"Port {port} of {host} is in use: set docs.site.port to another one")
    state.parent.mkdir(parents=True, exist_ok=True)
    log = state.with_suffix(".log")
    with state.open("w") as stream, log.open("w") as output:
        fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)  # the server inherits it
        process = subprocess.Popen(command, cwd=root, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                   start_new_session=True, pass_fds=(stream.fileno(),))
        stream.write(f"{process.pid} http://{host}:{port}")
    deadline = time.monotonic() + _SERVER_SECONDS
    while not _answers(host, port):
        if process.poll() is not None:
            raise RuntimeError(f"The server stopped: {_ANSI.sub('', log.read_text()).strip()}")
        if time.monotonic() > deadline:
            _stop(state)
            raise RuntimeError(f"The server did not answer within {_SERVER_SECONDS} s, see {log}")
        time.sleep(0.1)
    print(f"Serving the manual at http://{host}:{port} until `gpgpu docs site:stop`. Its log is {log}", flush=True)


def _stop(state: Path) -> None:
    running = _server(state)
    if not running:
        print("The manual is not being served", flush=True)
        return
    for number in (signal.SIGTERM, signal.SIGKILL):
        os.killpg(running[0], number)  # its own session, so its own group
        deadline = time.monotonic() + _SERVER_SECONDS
        while time.monotonic() < deadline:
            if not _server(state):
                print(f"Stopped serving the manual at {running[1]}", flush=True)
                return
            time.sleep(0.1)
    raise RuntimeError(f"Process {running[0]} does not stop")


class ZensicalManual:
    def __init__(self, config: Config) -> None:
        settings = config.section("docs.site", _Site)
        self._file = config.repo_root / settings.config
        if not self._file.is_file():
            raise GpgpuError(f"docs.site.config not found: {self._file}")
        try:
            site = tomllib.loads(self._file.read_text(encoding="utf-8"))
        except tomllib.TOMLDecodeError as error:
            raise GpgpuError(f"Invalid TOML in {self._file}: {error}") from None
        site = site.get("project", site)
        docs_dir = _relative(site.get("docs_dir", "docs"), "docs_dir", self._file)
        site_dir = _relative(site.get("site_dir", "site"), "site_dir", self._file)
        custom_dir = (site.get("theme") or {}).get("custom_dir")
        # What is copied to the build folder: the configuration, the pages, and the theme overrides
        self._names = [self._file.name, docs_dir, *([_relative(custom_dir, "theme.custom_dir", self._file)] if custom_dir else [])]
        taken = {*self._names, _STATE, f"{_STATE}.log", ".cache"}
        if any(PurePosixPath(site_dir).is_relative_to(name) or PurePosixPath(name).is_relative_to(site_dir) for name in taken):
            raise GpgpuError(f"site_dir in {self._file} overlaps {', '.join(sorted(taken))}")
        self._sources, self._stage = self._file.parent, config.build_root / "docs"
        self._docs, self._site = self._sources / docs_dir, self._stage / site_dir
        self._nav = site.get("nav")
        self._base = urlsplit(site.get("site_url") or "/").path or "/"
        self._host, self._port = settings.host, settings.port
        self._state = self._stage / _STATE

    def _command(self, *arguments: str) -> list[str]:
        return [sys.executable, "-m", "zensical", *arguments, "--config-file", str(self._stage / self._file.name)]

    def problems(self) -> list[str]:
        return navigation_problems(self._docs, self._nav)

    def build(self) -> Step:
        command = self._command("build", "--strict", "--clean")
        sources = [self._file, *sorted(path for name in self._names[1:] for path in (self._sources / name).rglob("*")
                                       if path.is_file())]
        return Step(partial(_build, command, self._sources, self._stage, self._names, self._docs, self._nav, self._site,
                            self._base),
                    inputs=(*sources, Path(__file__)), outputs=(self._site / "index.html",),
                    fingerprint={"zensical": version("zensical")})

    def serve(self) -> Step:
        zensical = self._command("serve", "--dev-addr", f"{self._host}:{self._port}")
        plan = {"sources": str(self._sources), "stage": str(self._stage), "names": self._names, "command": zensical}
        command = [sys.executable, "-m", __name__, json.dumps(plan)]
        return Step(partial(_serve, command, self._stage, self._state, self._host, self._port), always_run=True)

    def stop(self) -> Step:
        return Step(partial(_stop, self._state), always_run=True)


if __name__ == "__main__":  # the background server that serve() starts
    _plan = json.loads(sys.argv[1])
    sys.exit(_mirror_and_serve(Path(_plan["sources"]), Path(_plan["stage"]), _plan["names"], _plan["command"]))
