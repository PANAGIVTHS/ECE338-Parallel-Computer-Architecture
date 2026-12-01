"""Basic checks of the CLI's structure. Nothing here starts a vendor tool."""
import ast
import json
import re
import socket
import sys
import time
from contextlib import nullcontext
from pathlib import Path
from types import SimpleNamespace

import pytest

from gpgpu.adapters.config import Config
from gpgpu.adapters.doit_engine import DoitEngine, _StateCheck
from gpgpu.adapters.host_headers import _write_platform
from gpgpu.adapters.manual import ZensicalManual, _serve, _stop, broken_targets, mirror, navigation_problems
from gpgpu.adapters.tools import Machine, check_version, version_current
from gpgpu.adapters.verilator import _open_waveform, _run_bench
from gpgpu.adapters.vivado.flow import timing_summary
from gpgpu.adapters.vivado.system_project import canonicalize
from gpgpu.api import GpgpuError, Step, SyncRefused, SyncReport, SyncState, Task, classify
from gpgpu.app.registry import Registry
from gpgpu.app.workspace import Workspace
from gpgpu.bootstrap import REPO_ROOT, open_workspace

PACKAGE = REPO_ROOT / "tools/gpgpu"
# Each layer may import itself and these. Only bootstrap.py sees everything.
ALLOWED = {"api": {"api"}, "app": {"api", "app"}, "plugins": {"api"}, "adapters": {"api", "adapters"}, "cli": {"api", "bootstrap", "cli"}}
TOOLS = {"subprocess", "doit", "pyslang", "yaml", "pydantic"}


def imports(path: Path) -> set[str]:
    found = set()
    for node in ast.walk(ast.parse(path.read_text())):
        if isinstance(node, ast.Import):
            found |= {alias.name for alias in node.names}
        elif isinstance(node, ast.ImportFrom) and node.level == 0:
            found.add(node.module or "")
        elif isinstance(node, ast.ImportFrom):
            found.add(f"gpgpu.{path.relative_to(PACKAGE).parts[0]}")  # a relative import stays in its layer
    return found


@pytest.mark.parametrize("layer", ALLOWED)
def test_layers_only_import_what_they_may(layer):
    for path in (PACKAGE / layer).rglob("*.py"):
        internal = {name.split(".")[1] for name in imports(path) if name.startswith("gpgpu.")}
        assert internal <= ALLOWED[layer], path


@pytest.mark.parametrize("layer", ["api", "app", "plugins"])
def test_only_adapters_touch_tools(layer):
    for path in (PACKAGE / layer).rglob("*.py"):
        assert not {name.split(".")[0] for name in imports(path)} & TOOLS, path


@pytest.mark.parametrize("layer", ["api", "app", "cli"])
def test_only_adapters_and_plugins_name_tools(layer):
    for path in (PACKAGE / layer).rglob("*.py"):
        assert not re.search(r"vivado|vitis|verilator|gcc|doit|\\bssh\\b", path.read_text(), re.I), path


def test_the_real_graph_loads_with_valid_categories():
    workspace = open_workspace()
    catalog = workspace._catalog
    assert not catalog.failures and not catalog.unavailable
    assert {"fpga", "rtl", "software", "vitis", "vivado", "docs"} <= {task.category for task in catalog.tasks.values()}
    assert {"vivado:ip:create", "rtl:identity", "fpga:programs:simple:run"} <= catalog.tasks.keys()
    assert workspace.projects() == ["ip", "system"]
    assert [task.command for task in workspace.tasks("vivado")] == [
        "ip:create", "ip:build", "system:create", "system:synthesis", "system:implementation", "system:bitstream", "system:build"]


def test_categories_stay_separate_except_for_quick_software_builds():
    workspace = open_workspace()
    for task in workspace._catalog.tasks.values():
        for need in (*task.needs, *task.setup):
            assert need.partition(":")[0] in (task.category, "software"), f"{task.name} would run {need}"
        for required in task.requires:
            assert workspace._catalog.tasks[required].step.outputs, f"{required} has nothing for {task.name} to check"


def test_every_input_another_task_produces_is_declared():
    """pydoit only knows a run's own tasks, so an undeclared producer would simply not run."""
    workspace = open_workspace()
    tasks = workspace._catalog.tasks
    producers: dict[Path, set[str]] = {}
    for task in tasks.values():
        for output in task.step.outputs:
            producers.setdefault(output, set()).add(task.name)
    for task in tasks.values():
        runs = workspace._closure(task.name)
        declared = {found.name for item in runs for name in (item.name, *item.requires) for found in workspace._closure(name)}
        for path in task.step.inputs:
            assert path not in producers or producers[path] & declared, f"{task.name} reads {path.name}"


def test_config_rejects_typos_and_names_the_source():
    with pytest.raises(GpgpuError, match="Unknown configuration option"):
        open_workspace(overrides=["no.such.key=1"])
    errors, _ = open_workspace(overrides=["hardware.vivado.jobs=0"]).validate()
    assert any("hardware.vivado.jobs" in error and "--set" in error for error in errors)


def test_sync_state_table():
    assert classify(False, False) is SyncState.IN_SYNC
    assert classify(True, False) is SyncState.PROJECT_AHEAD
    assert classify(False, True) is SyncState.SOURCE_AHEAD
    assert classify(True, True) is SyncState.DIVERGED


def test_canonicalize_sorts_only_net_pin_lists():
    text = "connect_bd_net -net n [get_bd_pins b/x] \\\n  [get_bd_pins a/y]\nset_property x y\n"
    assert canonicalize(text) == "connect_bd_net -net n [get_bd_pins a/y] \\\n[get_bd_pins b/x]\nset_property x y\n"


@pytest.mark.parametrize("value", [None, (1, 2), {"a": "b"}])
def test_state_probe_survives_the_database(value):
    check = _StateCheck(SimpleNamespace(key="k", state=lambda: value))
    assert check(None, {}) is False
    saved = SimpleNamespace(value_savers=[])
    check.configure_task(saved)
    assert check(None, json.loads(json.dumps(saved.value_savers[0]()))) is True


class FakeProject:
    name, create_task = "design", "good:create"
    blocked_by = frozenset({SyncState.SOURCE_AHEAD})
    state = SyncState.IN_SYNC

    def status(self):
        return SyncReport(self.name, self.state, source_changes=("design.tcl",))


class FakeEngine:
    def __init__(self, stale=()):
        self.ran = []
        self.loaded = []
        self.reasons = list(stale)

    def run(self, tasks, target, *, monitor):
        self.ran.append(target)
        self.loaded = sorted(task.name for task in tasks)
        return 0

    def stale(self, tasks):
        return self.reasons


def _workspace(plugins, engine=None):
    settings = SimpleNamespace(unknown_keys=list)
    environment = SimpleNamespace(checks=list, exclusive=lambda categories, command: nullcontext())
    return Workspace(settings, Registry(plugins), lambda port: None, engine or FakeEngine(), environment)


GOOD = SimpleNamespace(tasks=lambda backend: [Task("good:create", "Create.", Step(always_run=True)),
                                              Task("good:_stage", "Internal."), Task("good:all", "All.", needs=("good:create",))],
                       projects=lambda backend: [FakeProject()])


def _broken(backend):
    raise RuntimeError("no tool")


def test_one_plugin_failing_leaves_the_rest_usable():
    needs_broken = SimpleNamespace(tasks=lambda backend: [Task("down:x", "X.", needs=("bad:y",))])
    workspace = _workspace({"good": GOOD, "bad": SimpleNamespace(tasks=_broken), "down": needs_broken})
    assert [task.command for task in workspace.tasks("good")] == ["create", "all"]
    assert workspace.run("good:all") == 0
    with pytest.raises(GpgpuError, match="bad commands did not load: RuntimeError: no tool"):
        workspace.run("bad:y")
    with pytest.raises(GpgpuError, match="unavailable: it needs bad:y"):
        workspace.run("down:x")


def test_plugins_may_only_declare_their_own_category():
    workspace = _workspace({"other": GOOD})
    with pytest.raises(GpgpuError, match="may only declare other"):
        workspace.run("other:all")


def test_unknown_command_suggests_a_close_one():
    with pytest.raises(GpgpuError) as error:
        _workspace({"good": GOOD}).run("good:creat")
    assert "gpgpu good create" in error.value.hint


def test_required_tasks_are_checked_and_never_run(tmp_path):
    built = tmp_path / "platform.xsa"
    plugins = {"hw": SimpleNamespace(tasks=lambda backend: [Task("hw:build", "Build.", Step(always_run=True, outputs=(built,)))]),
               "sw": SimpleNamespace(tasks=lambda backend: [Task("sw:app", "App.", Step(always_run=True), requires=("hw:build",))])}
    engine = FakeEngine(stale=["rtl.sv changed"])
    workspace = _workspace(plugins, engine)
    with pytest.raises(GpgpuError, match="gpgpu sw app cannot start without platform.xsa") as error:
        workspace.run("sw:app")
    assert "`gpgpu hw build`" in error.value.hint and engine.ran == []
    built.touch()
    warnings = []
    assert workspace.run("sw:app", warn=warnings.append) == 0
    assert engine.loaded == ["sw:app"]  # the engine never even hears of hw:build
    assert "`gpgpu hw build` is out of date (rtl.sv changed)" in warnings[0]


def test_stages_and_log_numbers_follow_the_order_pydoit_runs_them(tmp_path):
    # vitis:build:host's shape: a deep chain declared before a need without needs of its own.
    stage = Step(action=lambda: None, always_run=True)
    tasks = [Task("sw:deep0", "D0.", stage), Task("sw:deep1", "D1.", stage, needs=("sw:deep0",)),
             Task("sw:leaf", "L.", stage), Task("sw:top", "T.", stage, needs=("sw:deep1", "sw:leaf"))]
    engine = DoitEngine(SimpleNamespace(repo_root=tmp_path, build_root=tmp_path / "build"))
    assert engine.run(tasks, "sw:top", monitor=False) == 0
    run_dir = next((tmp_path / "logs/runs").iterdir())
    stages = json.loads((run_dir / "run.json").read_text())["tasks"]
    assert stages == sorted(stages, key=lambda stage: stage["started_at"])
    assert [stage["log"] for stage in stages] == [f"{index:02d}_sw-{stage['task'][3:]}.log" for index, stage in enumerate(stages)]
    assert all((run_dir / stage["log"]).is_file() for stage in stages)


def test_one_command_per_category_of_a_build_tree(tmp_path):
    machine = Machine(SimpleNamespace(build_root=tmp_path))
    with machine.exclusive({"a"}, "gpgpu a x"):
        with pytest.raises(GpgpuError, match="`gpgpu a x` .* is using the a tasks"):
            with machine.exclusive({"a", "b"}, "gpgpu a y"):
                pass
        with machine.exclusive({"b"}, "gpgpu b y"):  # another category is free, again
            pass
    with machine.exclusive({"a"}, "gpgpu a z"):  # released
        pass


@pytest.mark.parametrize("state,refused", [(SyncState.IN_SYNC, False), (SyncState.SOURCE_AHEAD, True)])
def test_build_refuses_to_ignore_edits_to_its_project(state, refused, monkeypatch):
    monkeypatch.setattr(FakeProject, "state", state)
    engine = FakeEngine()
    workspace = _workspace({"good": GOOD}, engine)
    if refused:
        with pytest.raises(SyncRefused, match="would ignore design.tcl"):
            workspace.run("good:all")
        assert engine.ran == []
    else:
        assert workspace.run("good:all") == 0
        assert engine.ran == ["good:all"]


def test_timing_summary_reads_the_last_report_of_implementation(tmp_path):
    header = ("    WNS(ns)      TNS(ns)  TNS Failing Endpoints  TNS Total Endpoints      WHS(ns)      THS(ns)  THS Failing Endpoints"
              "  THS Total Endpoints     WPWS(ns)     TPWS(ns)  TPWS Failing Endpoints  TPWS Total Endpoints\n"
              "    -------      -------  ---------------------  -------------------      -------      -------\n")
    assert timing_summary(tmp_path) is None
    (tmp_path / "top_timing_summary_routed.rpt").write_text(
        header + "     -0.549       -5.417     24     71333      0.029      0.000     0     71283     1.043     0.000     0     19168\n")
    assert timing_summary(tmp_path)[1]["wns"] == -0.549
    (tmp_path / "top_timing_summary_postroute_physopted.rpt").write_text(
        header + "      0.012        0.000      0     71333      0.029      0.000     0     71283     1.043     0.000     0     19168\n")
    report, timing = timing_summary(tmp_path)
    assert report == "top_timing_summary_postroute_physopted.rpt"
    assert timing == {"wns": 0.012, "tns": 0.0, "failing": 0, "whs": 0.029, "ths": 0.0, "hold_failing": 0}


def test_check_version_needs_the_configured_release(tmp_path):
    tool = tmp_path / "vitis"
    tool.write_text("#!/bin/sh\necho '****** Vitis v2025.2 (64-bit)'\n")
    tool.chmod(0o755)
    check_version("Vitis", str(tool), "--version", "2025.2")
    assert version_current("Vitis", str(tool), "--version", "2025.2")
    for other in ("2025.1", "2025.21", "025.2"):
        with pytest.raises(RuntimeError, match=f"Vitis {other} required"):
            check_version("Vitis", str(tool), "--version", other)


def test_wave_opens_the_dump_without_waiting_for_the_viewer(tmp_path):
    dump, opened = tmp_path / "dumpfile.fst", tmp_path / "opened"
    with pytest.raises(FileNotFoundError, match="tests.rtl.trace.enabled"):
        _open_waveform("surfer", dump)
    dump.write_bytes(b"")
    with pytest.raises(FileNotFoundError, match="tools.surfer.command"):
        _open_waveform(str(tmp_path / "missing-viewer"), dump)
    viewer = tmp_path / "viewer"
    viewer.write_text(f'#!/bin/sh\necho "$1" > {opened}\nsleep 60\n')  # a window the command must not wait for
    viewer.chmod(0o755)
    started = time.monotonic()
    _open_waveform(str(viewer), dump)
    assert time.monotonic() - started < 5
    while not opened.exists() and time.monotonic() - started < 5:
        time.sleep(0.05)
    assert opened.read_text().strip() == str(dump)


def test_a_run_removes_the_previous_dump(tmp_path):
    (tmp_path / "cases").mkdir()
    build = tmp_path / "build"
    build.mkdir()
    dump = build / "dumpfile.fst"
    dump.write_bytes(b"previous run")
    simulator = tmp_path / "main"
    simulator.write_text("#!/bin/sh\necho done\n")  # a run without +DUMP_FILE writes no dump
    simulator.chmod(0o755)
    _run_bench([str(simulator)], tmp_path, build / "simulation.log", dump)
    assert not dump.exists()
    assert (build / "simulation.log").read_text() == "done\n"


def test_platform_header_exports_arrays_and_enum_names(tmp_path):
    package = tmp_path / "perf_pkg.sv"
    package.write_text("""
package Perf;
    (* host *) typedef enum logic [1:0] { G_A, G_B, G_C } group_t;
    (* host *) typedef enum logic [2:0] { ST_OK = 0, ST_ERR = 4 } status_t;
    (* host *) localparam group_t GROUP_OF [3] = '{ G_C, G_A, G_B };
    (* host *) localparam logic [7:0] BYTES [2] = '{ 8'h12, 8'hAB };
endpackage
""")
    header = tmp_path / "platform.h"
    settings = {"export_attribute": "host", "define_prefix": "GPGPU_", "interface_version": 3, "use_irq": True, "irq_id": 61,
                "host_map": {"monitor_base": 0x100000, "monitor_bytes": 0x100000, "boot_record_bytes": 0x1000}}
    _write_platform([package], tmp_path, settings, header)
    lines = {line.split()[1]: line.split(None, 2)[2] for line in header.read_text().splitlines()
             if line.startswith("#define GPGPU_")}
    # Members numbered 0 to N-1 also export their names, indexed by value
    assert lines["GPGPU_GROUP_NAMES"] == '{ "G_A", "G_B", "G_C" }'
    assert lines["GPGPU_GROUP_OF"] == "{ 2U, 0U, 1U }"
    assert lines["GPGPU_BYTES"] == "{ 0x12U, 0xABU }"
    # status_t is numbered 0 and 4: no name table
    assert lines["GPGPU_ST_ERR"] == "4U" and "GPGPU_STATUS_NAMES" not in lines


def test_the_manual_lists_every_page_once():
    assert ZensicalManual(Config(REPO_ROOT)).problems() == []


def test_the_manual_reports_pages_and_navigation_that_disagree(tmp_path):
    (tmp_path / "guide").mkdir()
    for page in ("index.md", "guide/a.md", "guide/lost.md"):
        (tmp_path / page).write_text("# Page\n")
    nav = ["index.md", {"Guide": [{"A": "guide/a.md"}, "guide/missing.md", "https://example.com/page.md"]}, {"Again": "guide/a.md"}]
    assert navigation_problems(tmp_path, nav) == [
        "guide/lost.md: not in the navigation",
        "guide/missing.md: in the navigation, but there is no such page",
        "guide/a.md: in the navigation more than once"]


def test_the_manual_is_copied_to_the_build_folder_and_kept_in_step(tmp_path):
    sources, stage = tmp_path / "docs", tmp_path / "build/docs"
    (sources / "manual/guide").mkdir(parents=True)
    (sources / "zensical.toml").write_text("[project]\n")
    (sources / "manual/index.md").write_text("# Home\n")
    (sources / "manual/guide/a.md").write_text("# A\n")
    (sources / "notes.md").write_text("not named, not copied\n")
    assert mirror(sources, stage, ["zensical.toml", "manual"])
    assert sorted(path.relative_to(stage).as_posix() for path in stage.rglob("*") if path.is_file()) == [
        "manual/guide/a.md", "manual/index.md", "zensical.toml"]
    assert not mirror(sources, stage, ["zensical.toml", "manual"])  # nothing changed
    (stage / "site").mkdir()
    (stage / "site/index.html").write_text("built")
    (sources / "manual/guide/a.md").unlink()
    (sources / "manual/guide").rmdir()
    (sources / "manual/index.md").write_text("# Home, edited\n")
    assert mirror(sources, stage, ["zensical.toml", "manual"])
    assert (stage / "manual/index.md").read_text() == "# Home, edited\n"
    assert not (stage / "manual/guide").exists()
    assert (stage / "site/index.html").read_text() == "built"  # not one of the names


def test_the_manual_is_built_under_the_build_folder():
    manual = ZensicalManual(Config(REPO_ROOT))
    assert manual._site.is_relative_to(Config(REPO_ROOT).build_root)
    assert manual._file == REPO_ROOT / "docs/zensical.toml"


def test_the_manual_reports_local_targets_that_lead_nowhere(tmp_path):
    (tmp_path / "guide").mkdir()
    (tmp_path / "a picture.png").write_bytes(b"")
    (tmp_path / "index.html").write_text('<a href="guide/">ok</a><a href="#top">ok</a><a href="https://example.com/x">ok</a>'
                                         '<img src="a%20picture.png?v=1"><img src="lost.png">')
    (tmp_path / "guide/index.html").write_text('<a href="../">ok</a><a href="/index.html">ok</a><a href="..">ok</a><a href="../lost/">x</a>')
    assert broken_targets(tmp_path) == ["guide/index.html: ../lost/ leads to no file", "index.html: lost.png leads to no file"]


def test_the_manual_resolves_absolute_targets_under_the_site_url(tmp_path):
    (tmp_path / "guide").mkdir()
    (tmp_path / "guide/index.html").write_text('<a href="/GPGPU/">ok</a><a href="/GPGPU">ok</a><a href="/GPGPU/guide/">ok</a>'
                                               '<a href="/guide/">x</a><a href="/GPGPUx/">x</a>')
    (tmp_path / "index.html").write_text("")
    assert broken_targets(tmp_path, "/GPGPU/") == ["guide/index.html: /guide/ leads to no file",
                                                   "guide/index.html: /GPGPUx/ leads to no file"]


def test_the_manual_is_served_without_waiting_for_the_server(tmp_path, capsys):
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    server = [sys.executable, "-m", "http.server", str(port), "--bind", "127.0.0.1"]
    state, other = tmp_path / "build/server", tmp_path / "other/server"
    _serve(server, tmp_path, state, "127.0.0.1", port)
    try:
        assert f"Serving the manual at http://127.0.0.1:{port}" in capsys.readouterr().out
        _serve(server, tmp_path, state, "127.0.0.1", port)
        assert "Already serving" in capsys.readouterr().out
        with pytest.raises(RuntimeError, match="is in use"):
            _serve(server, tmp_path, other, "127.0.0.1", port)
    finally:
        _stop(state)
    assert "Stopped serving" in capsys.readouterr().out
    _stop(state)
    assert "not being served" in capsys.readouterr().out
    with pytest.raises(RuntimeError, match="The server stopped: no such page"):
        _serve([sys.executable, "-c", "print('no such page')"], tmp_path, state, "127.0.0.1", port)
