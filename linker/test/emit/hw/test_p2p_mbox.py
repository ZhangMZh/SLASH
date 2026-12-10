# ##################################################################################################
#  The MIT License (MIT)
#  Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
# ##################################################################################################

"""Unit tests for P2P mailbox static-shell wiring, p2p_mbox_ctx, and Tcl rendering."""

from importlib import resources
from pathlib import Path
from types import SimpleNamespace
import pytest

from slashkit.core.bd_ports import generate_bd_port_lines, load_bd_ports_from_lines
from slashkit.core.command_config import LinkerConfiguration
from slashkit.core.connectivity import StreamConnect
from slashkit.core.kernel import Kernel, KernelInstance
from slashkit.core.port import BusType, Port
from slashkit.emit.hw.tcl_gen import generate_tcl
from slashkit.emit.hw.user_region.p2p_mbox_ctx import (
    P2P_ANCHOR_NAME,
    P2P_ANCHOR_OFFSET,
    P2P_ANCHOR_RANGE,
    P2P_DEFAULT_URAM_CTRL,
    P2P_MBOX_INST,
    P2P_MBOX_RANGE,
    P2P_PL_BASE,
    P2P_PL_WINDOW_BYTES,
    assert_p2p_pl_window_spanned,
    build_p2p_mbox_context,
    build_p2p_pl_address_map,
)
from slashkit.emit.sim.tcl_gen import generate_sim_tcl


def _make_stream_kernel(name: str = "p2p_mbox_loopback", axis_width: int = 512) -> Kernel:
    ports = {
        "ap_clk": Port(name="ap_clk", ptype=BusType.CLOCK, width=1),
        "ap_rst_n": Port(name="ap_rst_n", ptype=BusType.RESET, width=1),
        "in_s": Port(name="in_s", ptype=BusType.AXIS, width=axis_width),
        "out_s": Port(name="out_s", ptype=BusType.AXIS, width=axis_width),
    }
    return Kernel(
        name=name,
        vlnv=f"xilinx.com:hls:{name}:1.0",
        ports=ports,
        component_xml_path=Path("/tmp/dummy_component.xml"),
    )


def _write_dummy_component_xml(kernel_dir: Path, name: str = "p2p_mbox_loopback", with_ctrl: bool = False) -> Path:
    kernel_dir.mkdir(parents=True, exist_ok=True)
    ctrl_mmap = ""
    ctrl_bif = ""
    if with_ctrl:
        ctrl_mmap = """
  <spirit:memoryMaps>
    <spirit:memoryMap>
      <spirit:name>s_axi_control</spirit:name>
      <spirit:addressBlock>
        <spirit:name>Reg</spirit:name>
        <spirit:baseAddress>0</spirit:baseAddress>
        <spirit:range>65536</spirit:range>
        <spirit:width>32</spirit:width>
        <spirit:usage>register</spirit:usage>
      </spirit:addressBlock>
    </spirit:memoryMap>
  </spirit:memoryMaps>"""
        ctrl_bif = """
    <spirit:busInterface>
      <spirit:name>s_axi_control</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="aximm" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="aximm_rtl" spirit:version="1.0"/>
      <spirit:slave>
        <spirit:memoryMapRef spirit:memoryMapRef="s_axi_control"/>
      </spirit:slave>
    </spirit:busInterface>"""

    xml = f"""<?xml version="1.0" encoding="UTF-8"?>
<spirit:component xmlns:xilinx="http://www.xilinx.com"
                  xmlns:spirit="http://www.spiritconsortium.org/XMLSchema/SPIRIT/1685-2009"
                  xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance">
  <spirit:vendor>xilinx.com</spirit:vendor>
  <spirit:library>hls</spirit:library>
  <spirit:name>{name}</spirit:name>
  <spirit:version>1.0</spirit:version>
  <spirit:busInterfaces>{ctrl_bif}
    <spirit:busInterface>
      <spirit:name>in_s</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis_rtl" spirit:version="1.0"/>
      <spirit:slave/>
      <spirit:portMaps>
        <spirit:portMap>
          <spirit:logicalPort><spirit:name>TDATA</spirit:name></spirit:logicalPort>
          <spirit:physicalPort><spirit:name>in_s_TDATA</spirit:name></spirit:physicalPort>
        </spirit:portMap>
      </spirit:portMaps>
    </spirit:busInterface>
    <spirit:busInterface>
      <spirit:name>out_s</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis_rtl" spirit:version="1.0"/>
      <spirit:master/>
      <spirit:portMaps>
        <spirit:portMap>
          <spirit:logicalPort><spirit:name>TDATA</spirit:name></spirit:logicalPort>
          <spirit:physicalPort><spirit:name>out_s_TDATA</spirit:name></spirit:physicalPort>
        </spirit:portMap>
      </spirit:portMaps>
    </spirit:busInterface>
    <spirit:busInterface>
      <spirit:name>ap_clk</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="clock" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="clock_rtl" spirit:version="1.0"/>
      <spirit:slave/>
      <spirit:portMaps>
        <spirit:portMap>
          <spirit:logicalPort><spirit:name>CLK</spirit:name></spirit:logicalPort>
          <spirit:physicalPort><spirit:name>ap_clk</spirit:name></spirit:physicalPort>
        </spirit:portMap>
      </spirit:portMaps>
    </spirit:busInterface>
    <spirit:busInterface>
      <spirit:name>ap_rst_n</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="reset" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="reset_rtl" spirit:version="1.0"/>
      <spirit:slave/>
      <spirit:portMaps>
        <spirit:portMap>
          <spirit:logicalPort><spirit:name>RST</spirit:name></spirit:logicalPort>
          <spirit:physicalPort><spirit:name>ap_rst_n</spirit:name></spirit:physicalPort>
        </spirit:portMap>
      </spirit:portMaps>
    </spirit:busInterface>
  </spirit:busInterfaces>{ctrl_mmap}
  <spirit:model>
    <spirit:ports>
      <spirit:port>
        <spirit:name>ap_clk</spirit:name>
        <spirit:wire><spirit:direction>in</spirit:direction></spirit:wire>
      </spirit:port>
      <spirit:port>
        <spirit:name>ap_rst_n</spirit:name>
        <spirit:wire><spirit:direction>in</spirit:direction></spirit:wire>
      </spirit:port>
      <spirit:port>
        <spirit:name>in_s_TDATA</spirit:name>
        <spirit:wire>
          <spirit:direction>in</spirit:direction>
          <spirit:vector><spirit:left>511</spirit:left><spirit:right>0</spirit:right></spirit:vector>
        </spirit:wire>
      </spirit:port>
      <spirit:port>
        <spirit:name>out_s_TDATA</spirit:name>
        <spirit:wire>
          <spirit:direction>out</spirit:direction>
          <spirit:vector><spirit:left>511</spirit:left><spirit:right>0</spirit:right></spirit:vector>
        </spirit:wire>
      </spirit:port>
    </spirit:ports>
  </spirit:model>
</spirit:component>
"""
    comp_xml = kernel_dir / "component.xml"
    comp_xml.write_text(xml, encoding="utf-8")
    return comp_xml


def test_compute_static_shell_p2p_apertures_and_remaps():
    top = resources.files("slashkit.resources.base.compute.scripts").joinpath("top.tcl").read_text()
    slash_base = resources.files("slashkit.resources.base.compute.scripts").joinpath("slash_base.tcl").read_text()

    # 1. PF3 BAR4 -> 128 MiB @ 0x203_0000_0000 on CPM_PCIE_NOC_1 -> M05_INI -> slash/S_P2P_PL_INI
    assert "CONFIG.APERTURES {{0x203_0000_0000 0x800_0000}}" in top
    assert "M05_INI {read_bw {64} write_bw {750} read_avg_burst {32} write_avg_burst {32} initial_boot {false}}" in top
    assert "set_property APERTURES {{0x203_0000_0000 128M}} [get_bd_intf_pins /slash/S_P2P_PL_INI]" in top
    assert "[get_bd_intf_pins slash/S_P2P_PL_INI] [get_bd_intf_pins static_region/M05_INI]" in top

    # 2. QDMA_SLAVE_BRIDGE_0 -> 4 GiB @ 0x80_0000_0000, 12800 MB/s burst 32 (4 MiB/window = 1 GiB / 256)
    assert "CPM_PCIE0_PCIE_REGION_2_EN {1}" in top
    assert "CPM_PCIE0_PCIE_REGION_2_NUM_WINDOW {256}" in top
    assert "CPM_PCIE0_PCIE_REGION_2_SIZE {1}" in top
    assert "set_property APERTURES {{0x80_0000_0000 4G}} [get_bd_intf_pins /slash/QDMA_SLAVE_BRIDGE_0]" in top
    assert "M00_AXI {read_bw {12800} write_bw {12800} read_avg_burst {32} write_avg_burst {32}}" in top
    assert "assign_bd_address -offset 0x008000000000 -range 0x000100000000 -target_address_space [get_bd_addr_spaces slash/traffic_virt_4/Data_m_axi_gmem0] [get_bd_addr_segs static_region/aved/cips/NOC_CPM_PCIE_0/pspmc_0_psv_noc_pcie_2]" in top

    # 3. CPM5_DMA0_CSR (0xFC00_0000, 16 MiB) remapped to PF2 BAR4 + 0x0100_0000 (0x204_0100_0000)
    assert "M01_AXI {{0x20401000000 0x000FC000000 0x01000000}}" in top
    assert "assign_bd_address -offset 0x020401000000 -range 0x01000000 -target_address_space [get_bd_addr_spaces static_region/aved/cips/CPM_PCIE_NOC_0] [get_bd_addr_segs static_region/aved/cips/NOC_PMC_AXI_0/pspmc_0_psv_cpm]" in top

    # 4. slash_base.tcl preserves S_P2P_PL_INI 128 MiB span with default URAM + window anchor
    assert "create_bd_intf_port -mode Slave -vlnv xilinx.com:interface:inimm_rtl:1.0 S_P2P_PL_INI" in slash_base
    assert "p2p_pl_window_anchor" in slash_base
    assert "0x020307FF0000" in slash_base


def test_p2p_pl_window_anchor_span_assertions():
    for enabled in (True, False):
        segs = build_p2p_pl_address_map(enabled)
        assert_p2p_pl_window_spanned(segs)
        low = min(s["offset"] for s in segs)
        high = max(s["offset"] + s["range"] for s in segs)
        assert low == P2P_PL_BASE
        assert high - low == P2P_PL_WINDOW_BYTES
        by_inst = {s["inst"]: s for s in segs}
        assert by_inst[P2P_ANCHOR_NAME]["offset"] == P2P_ANCHOR_OFFSET
        assert by_inst[P2P_ANCHOR_NAME]["range"] == P2P_ANCHOR_RANGE
        if enabled:
            assert by_inst[P2P_MBOX_INST]["range"] == P2P_MBOX_RANGE
        else:
            assert P2P_DEFAULT_URAM_CTRL in by_inst

    # Missing anchor must fail fast to prevent NOC-Validation-16
    only_mbox = [s for s in build_p2p_pl_address_map(True) if s["inst"] != P2P_ANCHOR_NAME]
    with pytest.raises(ValueError, match="NOC-Validation-16"):
        assert_p2p_pl_window_spanned(only_mbox)


def test_p2p_mbox_context_validation():
    krnl = _make_stream_kernel()
    instances = {"loop_0": KernelInstance(name="loop_0", kernel=krnl)}
    streams = [
        StreamConnect("p2p_mbox", "axis_out", "loop_0", "in_s"),
        StreamConnect("loop_0", "out_s", "p2p_mbox", "axis_in"),
    ]
    ctx = build_p2p_mbox_context(instances, streams, shell_type="compute")
    assert ctx["p2p_mbox_enabled"] is True
    assert ctx["p2p_mbox_host_sources"] == [f"{P2P_MBOX_INST}/m_axi_host"]
    assert ctx["streams_leftover"] == []
    assert len(ctx["p2p_mbox_streams"]) == 2
    out_edge = ctx["p2p_mbox_streams"][0]
    assert out_edge["src_pin"] == f"{P2P_MBOX_INST}/axis_out"
    assert out_edge["dst_pin"] == "loop_0/in_s"
    assert out_edge["fifo_depth"] == 512

    # Service shell must reject p2p_mbox
    with pytest.raises(ValueError, match="shell=compute"):
        build_p2p_mbox_context(instances, streams, shell_type="service")

    # Wrong width kernel port must be rejected
    narrow = _make_stream_kernel(axis_width=256)
    with pytest.raises(ValueError, match="512-bit"):
        build_p2p_mbox_context(
            {"loop_0": KernelInstance(name="loop_0", kernel=narrow)},
            streams,
            shell_type="compute",
        )


def test_bd_ports_skip_s_p2p_pl_ini_in_terminators():
    bd = load_bd_ports_from_lines(generate_bd_port_lines(num_ddr=12, num_virt=0))
    assert bd.get("P2P_PL").rtl_name == "S_P2P_PL_INI"


@pytest.mark.parametrize("use_p2p_mbox", [True, False])
def test_render_compute_tcl_with_and_without_p2p_mbox(tmp_path: Path, use_p2p_mbox: bool):
    comp_xml = _write_dummy_component_xml(
        tmp_path / "ip" / "p2p_mbox_loopback",
        name="p2p_mbox_loopback",
        with_ctrl=not use_p2p_mbox,
    )
    cfg_lines = [
        "[connectivity]",
        "shell=compute",
        "nk=p2p_mbox_loopback:1:loop_0",
    ]
    if use_p2p_mbox:
        cfg_lines += [
            "stream_connect=p2p_mbox.axis_out:loop_0.in_s",
            "stream_connect=loop_0.out_s:p2p_mbox.axis_in",
        ]
    cfg_file = tmp_path / "config.cfg"
    cfg_file.write_text("\n".join(cfg_lines) + "\n", encoding="utf-8")

    out_vbin = tmp_path / ("out_mbox.vbin" if use_p2p_mbox else "out_nombox.vbin")
    fake_vivado = tmp_path / "vivado"
    fake_vivado.write_text("#!/bin/sh\n", encoding="utf-8")
    args = SimpleNamespace(
        kernels=[comp_xml],
        config=cfg_file,
        platform="hw",
        out=out_vbin,
        vivado=fake_vivado,
        jobs=4,
        clock_hz=200_000_000,
        pre_synth_tcls=[],
    )
    lcfg = LinkerConfiguration(args)
    generate_tcl(lcfg)

    rendered = (lcfg.build_dir / "slash.tcl").read_text(encoding="utf-8")
    assert "set_property APERTURES {{0x80_0000_0000 4G}} [get_bd_intf_ports QDMA_SLAVE_BRIDGE_0]" in rendered
    assert "set_property APERTURES {{0x203_0000_0000 128M}} [get_bd_intf_ports S_P2P_PL_INI]" in rendered
    assert "assign_bd_address -offset 0x020307FF0000 -range 0x00010000 -target_address_space [get_bd_addr_spaces S_P2P_PL_INI] [get_bd_addr_segs p2p_pl_window_anchor/S_AXI/Reg] -force" in rendered
    assert "S_P2P_PL_INI" not in [
        line for line in rendered.splitlines() if "axi_register_slice_term" in line
    ]

    if use_p2p_mbox:
        assert "create_bd_cell -type ip -vlnv user.org:user:p2p_mbox:1.0 p2p_mbox_0" in rendered
        assert "set_property CONFIG.FIFO_DEPTH 512 $p2p_mbox_out_fifo" in rendered
        assert "connect_bd_intf_net [get_bd_intf_pins p2p_mbox_0/m_axi_host] [get_bd_intf_pins /qdma_slave_bridge_noc/S00_AXI]" in rendered
        assert "slash_add_noc_guard guard_p2p_mbox_0_m_axi_host p2p_mbox_0/m_axi_host p2p_mbox_0/aclk ilreduced_logic_0/Res" in rendered
        assert "assign_bd_address -offset 0x020300000000 -range 0x00080000 -target_address_space [get_bd_addr_spaces S_P2P_PL_INI] [get_bd_addr_segs p2p_mbox_0/s_axi/reg0] -force" in rendered
        assert "p2p_pl_default_uram_ctrl" not in rendered

        # Also verify simulation Tcl rendering for freerunning ap_ctrl_none + p2p_mbox
        sim_args = SimpleNamespace(**{**vars(args), "platform": "sim", "out": tmp_path / "out_sim.vbin"})
        sim_lcfg = LinkerConfiguration(sim_args)
        generate_sim_tcl(sim_lcfg)
        sim_tcl = (sim_lcfg.build_dir / "run_pre.tcl").read_text(encoding="utf-8")
        assert "user.org:user:p2p_mbox:1.0 p2p_mbox_0" in sim_tcl
        assert "assign_bd_address -offset 0x020300000000 -range 512K [get_bd_addr_segs /p2p_mbox_0/s_axi/reg0]" in sim_tcl
        assert "assign_bd_address -offset 0x008000000000 -range 128M [get_bd_addr_segs /bram_ctrl_host/S_AXI/Mem0]" in sim_tcl
    else:
        assert "p2p_mbox_0" not in rendered
        assert "p2p_pl_default_uram_ctrl" in rendered
        assert "assign_bd_address -offset 0x020300000000 -range 0x00040000 -target_address_space [get_bd_addr_spaces S_P2P_PL_INI] [get_bd_addr_segs p2p_pl_default_uram_ctrl/S_AXI/Mem0] -force" in rendered
