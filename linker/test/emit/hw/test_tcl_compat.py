"""Run hardware guard procedures with bounded Tcl substitutes for Vivado."""

from importlib import resources
import re
import shutil
import subprocess

import pytest


@pytest.fixture
def run_tcl(tmp_path):
    executable = shutil.which("tclsh")
    if executable is None:
        pytest.skip("Tcl interpreter is required for the Vivado guard tests")

    def run(script):
        path = tmp_path / "test.tcl"
        path.write_text(script)
        result = subprocess.run([executable, str(path)], cwd=tmp_path,
                                capture_output=True, text=True, timeout=10)
        assert result.returncode == 0, result.stdout + result.stderr
        return result.stdout
    return run


CDC_STUBS = r"""
set active_design parent
proc current_bd_design {args} {
    if {[llength $args]} {set ::active_design [lindex $args 0]}
    return $::active_design
}
proc get_bd_designs {name} {return $name}
proc get_files {args} {return /ip/component/bd_0/expanded.bd}
proc get_bd_cells {args} {
    set name [lindex $args end]
    if {[regexp {s00_nodes/s00_(.+)_node} $name -> channel]} {
        if {[lsearch -exact $::channels $channel] < 0} {return {}}
    }
    if {[string match *si_converter $name] && !$::converter} {return {}}
    return $name
}
proc get_property {prop cell} {
    if {$prop eq "CONFIG.Component_Name"} {return component}
    if {$prop eq "CONFIG.ACLK_RELATIONSHIP"} {return $::relationship}
    if {$prop eq "CONFIG.SYNCHRONIZATION_STAGES"} {return $::stages}
    if {$prop eq "CONFIG.MAX_PAYLD_BYTES"} {return $::payload}
    if {$prop eq "CONFIG.USER_WIDTH"} {error "USER_WIDTH is not payload width"}
    if {[regexp {CONFIG.(?:MSC000_)?([RW])DATA_WIDTH} $prop -> direction]} {
        set channel [string tolower $direction]
        if {[lsearch -exact $::channels $channel] < 0} {
            error "queried a missing data direction"
        }
        if {[string match CONFIG.MSC000_* $prop]} {return $::target_width}
        return 512
    }
    error "unexpected property $prop"
}
"""


@pytest.mark.parametrize("template", ["slash.tcl", "slash_compute.tcl"])
@pytest.mark.parametrize(
    "channels,converter,relationship,stages,payload,target_width,error",
    [
        ("ar aw w r b", 1, 0, 3, 64, 256, ""),
        ("ar r", 1, 0, 3, 64, 256, ""),
        ("aw w b", 1, 0, 3, 64, 256, ""),
        ("ar r", 0, 0, 3, 64, 256, ""),
        ("", 0, 0, 3, 64, 256, "no AXI channel"),
        ("ar aw b", 0, 0, 3, 64, 256, "no read or write"),
        ("ar r", 1, 1, 3, 64, 256, "asynchronous CDC"),
        ("aw w b", 1, 0, 2, 64, 256, "synchronization stages"),
        ("ar r", 0, 0, 3, 32, 256, "payload width changed"),
        ("ar r", 1, 0, 3, 64, 128, "converter widths"),
    ],
)
def test_hbm_cdc_guards(run_tcl, template, channels, converter,
                        relationship, stages, payload, target_width, error):
    source = resources.files(
        "slashkit.resources.templates").joinpath(template).read_text()
    proc = re.search(r"(?ms)^proc slash_check_hbm_cdc .*?^}\n", source).group()
    setup = f"""
set channels {{{channels}}}
set converter {converter}
set relationship {relationship}
set stages {stages}
set payload {payload}
set target_width {target_width}
set expected_error {{{error}}}
"""
    result = run_tcl(setup + CDC_STUBS + proc + r"""
set failed [catch {slash_check_hbm_cdc hbm_sc_00 512 256} msg]
if {$active_design ne "parent"} {error "outer BD was not restored"}
if {$expected_error eq ""} {
    if {$failed} {error $msg}
} elseif {!$failed || [string first $expected_error $msg] < 0} {
    error "expected '$expected_error', got '$msg' (failed=$failed)"
}
puts VERIFIED
""")
    assert "VERIFIED" in result


@pytest.mark.parametrize("mode", ["pass", "noc", "other"])
def test_pr_verify_keeps_only_images_allowed_by_policy(run_tcl, mode):
    source = resources.files("slashkit.resources.base.common.scripts").joinpath(
        "slash_prverify.tcl").read_text()
    result = run_tcl(f"set mode {mode}\n" + source + r"""
set warnings {}
proc send_msg_id {id level msg} {lappend ::warnings $level}
proc pr_verify {args} {
    set report [lindex $args 2]
    set fh [open $report w]
    if {$::mode eq "noc"} {puts $fh "ERROR: NOC-Validation-16"}
    if {$::mode eq "other"} {puts $fh "ERROR: another verification error"}
    close $fh
    if {$::mode ne "pass"} {error "verification failed"}
}
close [open partial.pdi w]
set failed [catch {slash_pr_verify static.dcp routed.dcp report.txt partial.pdi test} msg]
if {$mode eq "noc"} {
    if {!$failed || [file exists partial.pdi]} {error "bad NoC image survived"}
    if {[string first "not loadable" $msg] < 0} {error $msg}
} else {
    if {$failed || ![file exists partial.pdi]} {error "image was incorrectly rejected: $msg"}
}
if {$mode eq "other"} {
    if {$warnings ne [list "CRITICAL WARNING"]} {error "missing warning"}
} elseif {[llength $warnings]} {error "unexpected warning"}
puts VERIFIED
""")
    assert "VERIFIED" in result


def test_exported_build_scripts_keep_pr_verify_hooks(tmp_path):
    from slashkit.emit.render import export_package

    base = tmp_path / "base"
    export_package("slashkit.resources.base", base)
    common = base / "common/scripts"
    assert (common / "slash_prverify.tcl").is_file()
    user_build = (common / "slash_project_build.tcl").read_text()
    ordered = ["close_design", "close_project", "slash_pr_verify $static_shell_dcp",
               "open_checkpoint $routed_dcp", "write_debug_probes"]
    positions = [user_build.index(command) for command in ordered]
    assert positions == sorted(positions)
    assert "source [file join [file dirname [info script]] slash_prverify.tcl]" in user_build
    service_build = (
        base / "service/scripts/service_layer_build.tcl").read_text()
    assert "source [file join [file dirname [info script]] .. .. common scripts slash_prverify.tcl]" in service_build
    assert "slash_pr_verify $static_shell_dcp" in service_build


PIPE_BD_STUBS = r"""
array set ::cells {}
array set ::cell_vlnv {}
array set ::cell_cfg {}
array set ::intf_pins {}
array set ::intf_ports {}
array set ::pin_cell {}
array set ::pin_mode {}
array set ::pin_vlnv {}
array set ::pin_name {}
array set ::pin_cfg {}
array set ::nets {}
set ::next_net 0

proc def_cell {name vlnv} {
    set ::cells($name) $name
    set ::cell_vlnv($name) $vlnv
    set ::cell_cfg($name) {}
    return $name
}

proc def_intf_pin {cell name mode vlnv {cfg {}}} {
    set full "$cell/$name"
    lappend ::intf_pins($cell) $full
    set ::pin_cell($full) $cell
    set ::pin_mode($full) $mode
    set ::pin_vlnv($full) $vlnv
    set ::pin_name($full) $name
    set ::pin_cfg($full) $cfg
    return $full
}

proc def_intf_port {name mode vlnv {cfg {}}} {
    set ::intf_ports($name) $name
    set ::pin_mode($name) $mode
    set ::pin_vlnv($name) $vlnv
    set ::pin_name($name) $name
    set ::pin_cfg($name) $cfg
    return $name
}

proc connect_bd_intf_net {a b} {
    set id "net_[incr ::next_net]"
    set ::nets($id) [list $a $b]
    return $id
}

proc delete_bd_objs {net} {
    unset -nocomplain ::nets($net)
}

proc connect_bd_net {args} {}
proc get_bd_pins {args} { return [lindex $args end] }

proc create_bd_cell {args} {
    set vlnv [lindex $args [expr {[lsearch -exact $args -vlnv] + 1}]]
    set name [lindex $args end]
    def_cell $name $vlnv
    if {[string match "amd.com:slash:axis_pipe:*" $vlnv]} {
        # Before validate_bd_design, axis_pipe pins start at default until configured
        def_intf_pin $name s_axis Slave xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 1}
        def_intf_pin $name m_axis Master xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 1}
    } elseif {[string match "amd.com:slash:axi_pipe:*" $vlnv]} {
        def_intf_pin $name s_axi Slave xilinx.com:interface:aximm_rtl:1.0 {}
        def_intf_pin $name m_axi Master xilinx.com:interface:aximm_rtl:1.0 {}
    }
    return $name
}

proc set_property {args} {
    if {[lindex $args 0] eq "-dict"} {
        set d [lindex $args 1]
        set obj [lindex $args 2]
        set ::cell_cfg($obj) $d
    }
}

proc get_bd_cells {args} {
    set idx [lsearch -exact $args -of_objects]
    if {$idx >= 0} {
        set pin [lindex $args [expr {$idx + 1}]]
        if {[info exists ::pin_cell($pin)]} { return $::pin_cell($pin) }
        return ""
    }
    set name [lindex $args end]
    if {[info exists ::cells($name)]} { return $::cells($name) }
    return ""
}

proc get_bd_intf_nets {args} {
    set idx [lsearch -exact $args -of_objects]
    set pin [lindex $args [expr {$idx + 1}]]
    foreach {id ends} [array get ::nets] {
        if {[lsearch -exact $ends $pin] >= 0} { return $id }
    }
    return ""
}

proc _match_filter {pin expr_str} {
    if {$expr_str eq ""} { return 1 }
    if {$expr_str eq {MODE == Master && VLNV =~ "xilinx.com:interface:aximm_rtl:*"}} {
        return [expr {$::pin_mode($pin) eq "Master" && [string match "xilinx.com:interface:aximm_rtl:*" $::pin_vlnv($pin)]}]
    }
    if {$expr_str eq {VLNV =~ "xilinx.com:interface:axis_rtl:*"}} {
        return [string match "xilinx.com:interface:axis_rtl:*" $::pin_vlnv($pin)]
    }
    if {$expr_str eq {MODE == Slave}} {
        return [expr {$::pin_mode($pin) eq "Slave"}]
    }
    if {$expr_str eq {MODE == Master}} {
        return [expr {$::pin_mode($pin) eq "Master"}]
    }
    error "unsupported filter: $expr_str"
}

proc get_bd_intf_pins {args} {
    set of_idx [lsearch -exact $args -of_objects]
    set flt_idx [lsearch -exact $args -filter]
    set flt [expr {$flt_idx >= 0 ? [lindex $args [expr {$flt_idx + 1}]] : ""}]
    if {$of_idx >= 0} {
        set obj [lindex $args [expr {$of_idx + 1}]]
        set cand {}
        if {[info exists ::intf_pins($obj)]} {
            set cand $::intf_pins($obj)
        } elseif {[info exists ::nets($obj)]} {
            foreach end $::nets($obj) {
                if {[info exists ::pin_cell($end)]} { lappend cand $end }
            }
        }
        set out {}
        foreach p $cand {
            if {[_match_filter $p $flt]} { lappend out $p }
        }
        return $out
    }
    return [lindex $args end]
}

proc get_bd_intf_ports {args} {
    set of_idx [lsearch -exact $args -of_objects]
    if {$of_idx >= 0} {
        set net [lindex $args [expr {$of_idx + 1}]]
        if {![info exists ::nets($net)]} { return "" }
        foreach end $::nets($net) {
            if {[info exists ::intf_ports($end)]} { return $end }
        }
        return ""
    }
    return [lindex $args end]
}

proc get_property {args} {
    if {[lindex $args 0] eq "-quiet"} {
        set prop [lindex $args 1]
        set obj [lindex $args 2]
    } else {
        set prop [lindex $args 0]
        set obj [lindex $args 1]
    }
    if {$obj eq ""} { return "" }
    if {$prop eq "NAME"} {
        if {[info exists ::pin_name($obj)]} { return $::pin_name($obj) }
        return $obj
    }
    if {$prop eq "MODE"} { return $::pin_mode($obj) }
    if {$prop eq "VLNV"} {
        if {[info exists ::cell_vlnv($obj)]} { return $::cell_vlnv($obj) }
        if {[info exists ::pin_vlnv($obj)]} { return $::pin_vlnv($obj) }
        return ""
    }
    if {[string match "CONFIG.*" $prop]} {
        set key [string range $prop 7 end]
        if {[info exists ::pin_cfg($obj)] && [dict exists $::pin_cfg($obj) $key]} {
            return [dict get $::pin_cfg($obj) $key]
        }
        return ""
    }
    error "unexpected property $prop on $obj"
}

proc net_peer_of {pin} {
    set net [get_bd_intf_nets -quiet -of_objects $pin]
    if {$net eq ""} { return "" }
    foreach end $::nets($net) {
        if {$end ne $pin} { return $end }
    }
    return ""
}
"""


def _extract_pipe_procs(template: str) -> str:
    source = resources.files(
        "slashkit.resources.templates").joinpath(template).read_text()
    return re.search(
        r"(?ms)^proc slash_pipe_rst .*?^proc slash_pipe_kernel_masters .*?^}\n",
        source,
    ).group()


@pytest.mark.parametrize("template", ["slash.tcl", "slash_compute.tcl"])
@pytest.mark.parametrize(
    "kernel_order",
    ["w13_src w13_compute k_a k_b", "w13_compute w13_src k_b k_a"],
)
def test_pipe_kernel_masters_skips_redundant_8bit_spipe_on_axis_fifo_and_direct_streams(
    run_tcl, template, kernel_order
):
    procs = _extract_pipe_procs(template)
    result = run_tcl(PIPE_BD_STUBS + procs + f"""
# 1) 544-bit (68-byte) kernel-to-kernel stream through an unpropagated axis_data_fifo
#    (before validate_bd_design, axis_data_fifo defaults to TDATA_NUM_BYTES=1, HAS_*=0).
def_cell w13_src xilinx.com:hls:w13_loader:1.0
def_cell w13_compute xilinx.com:hls:w13_compute:1.0
def_cell axis_fifo_0 xilinx.com:ip:axis_data_fifo:2.0
def_intf_pin w13_src out_s Master xilinx.com:interface:axis_rtl:1.0 {{TDATA_NUM_BYTES 68 HAS_TKEEP 1 HAS_TLAST 1 TUSER_WIDTH 4}}
def_intf_pin axis_fifo_0 S_AXIS Slave xilinx.com:interface:axis_rtl:1.0 {{TDATA_NUM_BYTES 1 HAS_TKEEP 0 HAS_TLAST 0 TUSER_WIDTH 0}}
def_intf_pin axis_fifo_0 M_AXIS Master xilinx.com:interface:axis_rtl:1.0 {{TDATA_NUM_BYTES 1 HAS_TKEEP 0 HAS_TLAST 0 TUSER_WIDTH 0}}
def_intf_pin w13_compute in_s Slave xilinx.com:interface:axis_rtl:1.0 {{TDATA_NUM_BYTES 68 HAS_TKEEP 1 HAS_TLAST 1 TUSER_WIDTH 4}}
connect_bd_intf_net w13_src/out_s axis_fifo_0/S_AXIS
connect_bd_intf_net axis_fifo_0/M_AXIS w13_compute/in_s

# 2) 512-bit (64-byte) direct kernel-to-kernel stream without FIFO.
def_cell k_a xilinx.com:hls:k_a:1.0
def_cell k_b xilinx.com:hls:k_b:1.0
def_intf_pin k_a out_s Master xilinx.com:interface:axis_rtl:1.0 {{TDATA_NUM_BYTES 64 HAS_TLAST 1}}
def_intf_pin k_b in_s Slave xilinx.com:interface:axis_rtl:1.0 {{TDATA_NUM_BYTES 64 HAS_TLAST 1}}
connect_bd_intf_net k_a/out_s k_b/in_s

slash_pipe_kernel_masters [list {kernel_order}]
# Calling again must be idempotent (no duplicate pipes).
slash_pipe_kernel_masters [list {kernel_order}]

if {{[info exists ::cells(spipe_w13_compute_in_s)]}} {{
    error "redundant spipe inserted at axis_fifo_0/M_AXIS -> w13_compute/in_s"
}}
if {{[info exists ::cells(spipe_k_b_in_s)]}} {{
    error "redundant second spipe inserted at k_b/in_s"
}}
if {{![info exists ::cells(spipe_w13_src_out_s)] || ![info exists ::cells(spipe_k_a_out_s)]}} {{
    error "missing source spipe"
}}
if {{[dict get $::cell_cfg(spipe_w13_src_out_s) CONFIG.TDATA_NUM_BYTES] != 68}} {{
    error "wrong width on spipe_w13_src_out_s: $::cell_cfg(spipe_w13_src_out_s)"
}}
if {{[dict get $::cell_cfg(spipe_w13_src_out_s) CONFIG.TUSER_WIDTH] != 4 ||
     [dict get $::cell_cfg(spipe_w13_src_out_s) CONFIG.HAS_TLAST] != 1}} {{
    error "lost sideband config on spipe_w13_src_out_s: $::cell_cfg(spipe_w13_src_out_s)"
}}
if {{[dict get $::cell_cfg(spipe_k_a_out_s) CONFIG.TDATA_NUM_BYTES] != 64}} {{
    error "wrong width on spipe_k_a_out_s: $::cell_cfg(spipe_k_a_out_s)"
}}
if {{[net_peer_of axis_fifo_0/M_AXIS] ne "w13_compute/in_s"}} {{
    error "axis_fifo_0/M_AXIS is no longer directly wired to w13_compute/in_s"
}}
if {{[net_peer_of spipe_w13_src_out_s/m_axis] ne "axis_fifo_0/S_AXIS"}} {{
    error "spipe_w13_src_out_s/m_axis should drive axis_fifo_0/S_AXIS"
}}
puts VERIFIED
""")
    assert "VERIFIED" in result


@pytest.mark.parametrize("template", ["slash.tcl", "slash_compute.tcl"])
def test_pipe_kernel_masters_external_sources_keep_full_width_across_fifo(run_tcl, template):
    procs = _extract_pipe_procs(template)
    result = run_tcl(PIPE_BD_STUBS + procs + r"""
# 1) p2p_mbox_0/axis_out (64B) -> p2p_mbox_out_fifo (unpropagated 1B) -> loop_0/in_s (64B)
def_cell p2p_mbox_0 user.org:user:p2p_mbox:1.0
def_cell p2p_mbox_out_fifo xilinx.com:ip:axis_data_fifo:2.0
def_cell loop_0 xilinx.com:hls:loop:1.0
def_intf_pin p2p_mbox_0 axis_out Master xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 64 HAS_TKEEP 1 HAS_TSTRB 0 HAS_TLAST 1}
def_intf_pin p2p_mbox_out_fifo S_AXIS Slave xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 1 HAS_TKEEP 0 HAS_TSTRB 0 HAS_TLAST 0}
def_intf_pin p2p_mbox_out_fifo M_AXIS Master xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 1 HAS_TKEEP 0 HAS_TSTRB 0 HAS_TLAST 0}
def_intf_pin loop_0 in_s Slave xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 64 HAS_TKEEP 1 HAS_TSTRB 1 HAS_TLAST 1}
connect_bd_intf_net p2p_mbox_0/axis_out p2p_mbox_out_fifo/S_AXIS
connect_bd_intf_net p2p_mbox_out_fifo/M_AXIS loop_0/in_s

# 2) Network RX NoC master (64B) -> loop_0/rx_s (64B), and unconfigured BD port -> loop_0/ext_s (64B)
def_cell dcmac_axis_noc_s_0 xilinx.com:ip:axis_noc:1.0
def_intf_pin dcmac_axis_noc_s_0 M00_AXIS Master xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 64 HAS_TKEEP 1 HAS_TLAST 1}
def_intf_pin loop_0 rx_s Slave xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 64 HAS_TKEEP 1 HAS_TLAST 1}
connect_bd_intf_net dcmac_axis_noc_s_0/M00_AXIS loop_0/rx_s

def_intf_port ext_axis_in Slave xilinx.com:interface:axis_rtl:1.0 {}
def_intf_pin loop_0 ext_s Slave xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 64 HAS_TLAST 1}
connect_bd_intf_net ext_axis_in loop_0/ext_s

slash_pipe_kernel_masters [list loop_0]

if {[dict get $::cell_cfg(spipe_loop_0_in_s) CONFIG.TDATA_NUM_BYTES] != 64 ||
    [dict get $::cell_cfg(spipe_loop_0_in_s) CONFIG.HAS_TKEEP] != 1 ||
    [dict get $::cell_cfg(spipe_loop_0_in_s) CONFIG.HAS_TSTRB] != 0 ||
    [dict get $::cell_cfg(spipe_loop_0_in_s) CONFIG.HAS_TLAST] != 1} {
    error "p2p_mbox spipe misconfigured: $::cell_cfg(spipe_loop_0_in_s)"
}
if {[net_peer_of p2p_mbox_0/axis_out] ne "spipe_loop_0_in_s/s_axis" ||
    [net_peer_of spipe_loop_0_in_s/m_axis] ne "p2p_mbox_out_fifo/S_AXIS" ||
    [net_peer_of p2p_mbox_out_fifo/M_AXIS] ne "loop_0/in_s"} {
    error "unexpected p2p_mbox pipe placement"
}
if {[dict get $::cell_cfg(spipe_loop_0_rx_s) CONFIG.TDATA_NUM_BYTES] != 64} {
    error "network rx spipe misconfigured: $::cell_cfg(spipe_loop_0_rx_s)"
}
if {[dict get $::cell_cfg(spipe_loop_0_ext_s) CONFIG.TDATA_NUM_BYTES] != 64 ||
    [dict get $::cell_cfg(spipe_loop_0_ext_s) CONFIG.HAS_TLAST] != 1} {
    error "external BD port fallback failed: $::cell_cfg(spipe_loop_0_ext_s)"
}
puts VERIFIED
""")
    assert "VERIFIED" in result


@pytest.mark.parametrize("shell", ["compute", "service"])
def test_rendered_fifo_stream_tcl_inserts_single_wide_spipe(run_tcl, tmp_path, shell):
    from types import SimpleNamespace
    from slashkit.core.command_config import LinkerConfiguration
    from slashkit.emit.hw.tcl_gen import generate_tcl

    def write_axis_kernel(kdir, name):
        kdir.mkdir(parents=True, exist_ok=True)
        xml = f"""<?xml version="1.0" encoding="UTF-8"?>
<spirit:component xmlns:xilinx="http://www.xilinx.com"
                  xmlns:spirit="http://www.spiritconsortium.org/XMLSchema/SPIRIT/1685-2009">
  <spirit:vendor>xilinx.com</spirit:vendor>
  <spirit:library>hls</spirit:library>
  <spirit:name>{name}</spirit:name>
  <spirit:version>1.0</spirit:version>
  <spirit:busInterfaces>
    <spirit:busInterface>
      <spirit:name>s_axi_control</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="aximm" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="aximm_rtl" spirit:version="1.0"/>
      <spirit:slave><spirit:memoryMapRef spirit:memoryMapRef="s_axi_control"/></spirit:slave>
    </spirit:busInterface>
    <spirit:busInterface>
      <spirit:name>in_s</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis_rtl" spirit:version="1.0"/>
      <spirit:slave/>
      <spirit:parameters>
        <spirit:parameter><spirit:name>TDATA_NUM_BYTES</spirit:name><spirit:value>68</spirit:value></spirit:parameter>
      </spirit:parameters>
    </spirit:busInterface>
    <spirit:busInterface>
      <spirit:name>out_s</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="interface" spirit:name="axis_rtl" spirit:version="1.0"/>
      <spirit:master/>
      <spirit:parameters>
        <spirit:parameter><spirit:name>TDATA_NUM_BYTES</spirit:name><spirit:value>68</spirit:value></spirit:parameter>
      </spirit:parameters>
    </spirit:busInterface>
    <spirit:busInterface>
      <spirit:name>ap_clk</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="clock" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="clock_rtl" spirit:version="1.0"/>
      <spirit:slave/>
    </spirit:busInterface>
    <spirit:busInterface>
      <spirit:name>ap_rst_n</spirit:name>
      <spirit:busType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="reset" spirit:version="1.0"/>
      <spirit:abstractionType spirit:vendor="xilinx.com" spirit:library="signal" spirit:name="reset_rtl" spirit:version="1.0"/>
      <spirit:slave/>
    </spirit:busInterface>
  </spirit:busInterfaces>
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
  </spirit:memoryMaps>
</spirit:component>
"""
        comp = kdir / "component.xml"
        comp.write_text(xml, encoding="utf-8")
        return comp

    w13_src = write_axis_kernel(tmp_path / "ip/w13_loader", "w13_loader")
    w13_dst = write_axis_kernel(tmp_path / "ip/w13_compute", "w13_compute")
    cfg = tmp_path / "config.cfg"
    cfg.write_text(
        f"[connectivity]\n"
        f"shell={shell}\n"
        f"nk=w13_loader:1:w13_loader_0\n"
        f"nk=w13_compute:1:w13_compute_0\n"
        f"stream_connect=w13_loader_0.out_s:w13_compute_0.in_s:512\n",
        encoding="utf-8",
    )
    fake_vivado = tmp_path / "vivado"
    fake_vivado.write_text("#!/bin/sh\n", encoding="utf-8")
    lcfg = LinkerConfiguration(
        SimpleNamespace(
            kernels=[w13_src, w13_dst],
            config=cfg,
            platform="hw",
            out=tmp_path / f"infer_{shell}.vbin",
            vivado=fake_vivado,
            jobs=4,
            clock_hz=200_000_000,
            pre_synth_tcls=[],
        )
    )
    generate_tcl(lcfg)
    rendered = (lcfg.build_dir / "slash.tcl").read_text(encoding="utf-8")
    axis_block = re.search(
        r"(?ms)^# === AXIS stream connections from config ===.*?^# === (?:AXIS network|AXI Register Slice)",
        rendered,
    ).group()
    pipe_block = re.search(
        r"(?ms)^proc slash_pipe_rst .*?^slash_pipe_kernel_masters \[list .*?\]\n",
        rendered,
    ).group()
    out = run_tcl(
        PIPE_BD_STUBS
        + r"""
rename create_bd_cell _orig_create_bd_cell
proc create_bd_cell {args} {
    set vlnv [lindex $args [expr {[lsearch -exact $args -vlnv] + 1}]]
    set name [_orig_create_bd_cell {*}$args]
    if {[string match "xilinx.com:ip:axis_data_fifo:*" $vlnv]} {
        def_intf_pin $name S_AXIS Slave xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 1 HAS_TLAST 0}
        def_intf_pin $name M_AXIS Master xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 1 HAS_TLAST 0}
    }
    return $name
}
def_cell w13_loader_0 xilinx.com:hls:w13_loader:1.0
def_cell w13_compute_0 xilinx.com:hls:w13_compute:1.0
def_intf_pin w13_loader_0 out_s Master xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 68 HAS_TLAST 1}
def_intf_pin w13_compute_0 in_s Slave xilinx.com:interface:axis_rtl:1.0 {TDATA_NUM_BYTES 68 HAS_TLAST 1}
"""
        + axis_block
        + "\n"
        + pipe_block
        + r"""
if {[info exists ::cells(spipe_w13_compute_0_in_s)]} {
    error "redundant spipe_w13_compute_0_in_s inserted at axis_fifo_0/M_AXIS"
}
if {[dict get $::cell_cfg(spipe_w13_loader_0_out_s) CONFIG.TDATA_NUM_BYTES] != 68} {
    error "expected 68-byte spipe, got $::cell_cfg(spipe_w13_loader_0_out_s)"
}
if {[net_peer_of axis_fifo_0/M_AXIS] ne "w13_compute_0/in_s"} {
    error "axis_fifo_0/M_AXIS disconnected from w13_compute_0/in_s"
}
puts E2E_VERIFIED
"""
    )
    assert "INFO: slash data-path pipelines: 1" in out
    assert "E2E_VERIFIED" in out

