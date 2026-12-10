# ##################################################################################################
#  The MIT License (MIT)
#  Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
#
#  Permission is hereby granted, free of charge, to any person obtaining a copy of this software
#  and associated documentation files (the "Software"), to deal in the Software without restriction,
#  including without limitation the rights to use, copy, modify, merge, publish, distribute,
#  sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
#  furnished to do so, subject to the following conditions:
#
#  The above copyright notice and this permission notice shall be included in all copies or
#  substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
# NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
# NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
# DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
# ##################################################################################################

"""! @brief Built-in P2P URAM Mailbox (`p2p_mbox`) & `S_P2P_PL_INI` window builder.

Parses freerunning AXI4-Stream mailbox endpoints:
  - `stream_connect=p2p_mbox.axis_out:<krnl>.<port>[:fifo_depth]`
  - `stream_connect=<krnl>.<port>:p2p_mbox.axis_in[:fifo_depth]`

When referenced on the compute shell:
  1. Instantiates `p2p_mbox_0` (`user.org:user:p2p_mbox:1.0`) behind `p2p_pl_noc` + `p2p_pl_sc`
     at `0x0203_0000_0000` (`512 KiB`: `0x0_0000..0x3_FFFF` 256 KiB true dual-port URAM +
     `0x4_0000..0x4_007F` Doorbell & Diagnostics), plus `p2p_pl_window_anchor` (`64 KiB` at
     `0x0203_07FF_0000`) so `p2p_pl_noc/M00_AXI` spans the exact `128 MiB` aperture.
  2. Automatically inserts a `512`-deep `axis_data_fifo` (32 KiB prefetch buffer) on
     `p2p_mbox_0/axis_out` unless the user specifies an explicit FIFO depth.
  3. Routes `p2p_mbox_0/m_axi_host` into `host_ctx.py` (`/qdma_slave_bridge_noc/S00_AXI`).

When `p2p_mbox` is NOT referenced on the compute shell:
  - Connects `p2p_pl_noc` -> `p2p_pl_sc` -> idle `256 KiB` default URAM (`0x0203_0000_0000`) +
    `p2p_pl_window_anchor` (`0x0203_07FF_0000`), preserving identical `128 MiB` NoC NSU span across
    all dynamic RMs and static shell (`pr_verify` `NOC-Validation-16` clean).
"""

from __future__ import annotations
import re
from typing import Dict, List, Optional, Tuple

from slashkit.core.kernel import KernelInstance
from slashkit.core.port import BusType

P2P_PL_ADDR_SPACE = "S_P2P_PL_INI"
P2P_PL_BASE = 0x0203_0000_0000
P2P_PL_WINDOW_BYTES = 0x0800_0000      # 128 MiB

P2P_MBOX_INST = "p2p_mbox_0"
P2P_MBOX_VLNV = "user.org:user:p2p_mbox:1.0"
P2P_MBOX_BUSIF = "s_axi"
P2P_MBOX_SEGMENT = "reg0"
P2P_MBOX_RANGE = 0x0008_0000           # 512 KiB [0x0_0000..0x7_FFFF]

P2P_DEFAULT_URAM_CTRL = "p2p_pl_default_uram_ctrl"
P2P_DEFAULT_URAM_MEM = "p2p_pl_default_uram"
P2P_DEFAULT_URAM_BUSIF = "S_AXI"
P2P_DEFAULT_URAM_SEGMENT = "Mem0"
P2P_DEFAULT_URAM_RANGE = 0x0004_0000   # 256 KiB

P2P_ANCHOR_NAME = "p2p_pl_window_anchor"
P2P_ANCHOR_BUSIF = "S_AXI"
P2P_ANCHOR_SEGMENT = "Reg"
P2P_ANCHOR_RANGE = 0x0001_0000         # 64 KiB
P2P_ANCHOR_OFFSET = P2P_PL_BASE + P2P_PL_WINDOW_BYTES - P2P_ANCHOR_RANGE

DEFAULT_OUT_FIFO_DEPTH = 512

_P2P_EP_RE = re.compile(r"^p2p_mbox(?:_0)?\.([A-Za-z0-9_]+)$", re.IGNORECASE)


def _port_norm(s: str) -> str:
    return re.sub(r"[^a-z0-9]", "", s.lower())


def _resolve_port_name(kernel, requested: str) -> str:
    if requested in kernel.ports:
        return requested
    low = {n.lower(): n for n in kernel.ports.keys()}
    rlow = requested.lower()
    if rlow in low:
        return low[rlow]
    norm_map = {_port_norm(n): n for n in kernel.ports.keys()}
    rnorm = _port_norm(requested)
    if rnorm in norm_map:
        return norm_map[rnorm]
    raise KeyError(
        f"Kernel '{kernel.name}' has no port named '{requested}'. "
        f"Available: {list(kernel.ports.keys())}"
    )


def is_p2p_mbox_endpoint(ep: str) -> bool:
    return _P2P_EP_RE.match(ep or "") is not None


def _parse_p2p_endpoint(ep: str) -> str:
    m = _P2P_EP_RE.match(ep or "")
    if not m:
        raise ValueError(
            f"Invalid p2p_mbox endpoint '{ep}'. Expected 'p2p_mbox.axis_out' or 'p2p_mbox.axis_in'."
        )
    port = m.group(1).lower()
    if port not in ("axis_out", "axis_in"):
        raise ValueError(
            f"Invalid p2p_mbox port '{m.group(1)}' in '{ep}'. "
            "Supported ports are 'axis_out' (source) and 'axis_in' (sink)."
        )
    return port


def build_p2p_pl_address_map(p2p_mbox_enabled: bool) -> List[dict]:
    """! @brief Build the `S_P2P_PL_INI` address segments for `slash_compute.tcl`."""
    if p2p_mbox_enabled:
        low_seg = {
            "addr_space": P2P_PL_ADDR_SPACE,
            "inst": P2P_MBOX_INST,
            "busif": P2P_MBOX_BUSIF,
            "segment": P2P_MBOX_SEGMENT,
            "offset": P2P_PL_BASE,
            "range": P2P_MBOX_RANGE,
        }
    else:
        low_seg = {
            "addr_space": P2P_PL_ADDR_SPACE,
            "inst": P2P_DEFAULT_URAM_CTRL,
            "busif": P2P_DEFAULT_URAM_BUSIF,
            "segment": P2P_DEFAULT_URAM_SEGMENT,
            "offset": P2P_PL_BASE,
            "range": P2P_DEFAULT_URAM_RANGE,
        }
    anchor_seg = {
        "addr_space": P2P_PL_ADDR_SPACE,
        "inst": P2P_ANCHOR_NAME,
        "busif": P2P_ANCHOR_BUSIF,
        "segment": P2P_ANCHOR_SEGMENT,
        "offset": P2P_ANCHOR_OFFSET,
        "range": P2P_ANCHOR_RANGE,
    }
    return [low_seg, anchor_seg]


def assert_p2p_pl_window_spanned(
    p2p_pl_addr: List[dict],
    base_offset: int = P2P_PL_BASE,
    window_bytes: int = P2P_PL_WINDOW_BYTES,
) -> None:
    """! @brief Fail fast if `S_P2P_PL_INI` segments do not span `[base, base + 128 MiB)`."""
    if not p2p_pl_addr:
        raise ValueError(
            "S_P2P_PL_INI address map is empty; p2p_pl_window_anchor is missing"
        )
    low = min(a["offset"] for a in p2p_pl_addr)
    high = max(a["offset"] + a["range"] for a in p2p_pl_addr)
    expected_high = base_offset + window_bytes
    if low != base_offset or high != expected_high:
        raise ValueError(
            f"S_P2P_PL_INI map [{low:#x}, {high:#x}) does not match declared "
            f"aperture [{base_offset:#x}, {expected_high:#x}); "
            "pr_verify would fail with NOC-Validation-16"
        )


def build_p2p_mbox_context(
    instances: Dict[str, KernelInstance],
    streams: List[object],
    *,
    shell_type: str = "compute",
    clock_pin: str = "user_clk",
    reset_pin: str = "ilreduced_logic_0/Res",
    default_out_fifo_depth: Optional[int] = DEFAULT_OUT_FIFO_DEPTH,
) -> dict:
    """! @brief Extract `p2p_mbox` stream connections and construct `p2p_pl` template context."""
    p2p_streams: List[dict] = []
    leftover: List[object] = []
    out_connected = False
    in_connected = False

    for s in streams:
        src_ep = f"{s.src_inst}.{s.src_port}"
        dst_ep = f"{s.dst_inst}.{s.dst_port}"
        src_is_p2p = is_p2p_mbox_endpoint(src_ep)
        dst_is_p2p = is_p2p_mbox_endpoint(dst_ep)

        if not src_is_p2p and not dst_is_p2p:
            leftover.append(s)
            continue

        if str(shell_type).lower() != "compute":
            raise ValueError(
                f"stream_connect '{src_ep}:{dst_ep}' requires shell=compute "
                "(p2p_mbox uses PF3 BAR4 S_P2P_PL_INI on the compute shell)."
            )

        if src_is_p2p and dst_is_p2p:
            raise ValueError(
                f"stream_connect cannot connect p2p_mbox directly to p2p_mbox: '{src_ep}:{dst_ep}' "
                "(use Doorbell flags.loopback_bypass for hardware self-loopback)."
            )

        if src_is_p2p:
            p2p_port = _parse_p2p_endpoint(src_ep)
            if p2p_port != "axis_out":
                raise ValueError(
                    f"p2p_mbox.{p2p_port} cannot be used as a stream source in '{src_ep}:{dst_ep}'. "
                    "Use 'p2p_mbox.axis_out'."
                )
            if out_connected:
                raise ValueError("Duplicate stream_connect from p2p_mbox.axis_out")
            if s.dst_inst not in instances:
                raise KeyError(
                    f"Unknown destination instance '{s.dst_inst}' in '{src_ep}:{dst_ep}'"
                )
            dst_inst = instances[s.dst_inst]
            dst_port = _resolve_port_name(dst_inst.kernel, s.dst_port)
            dst_p = dst_inst.kernel.port(dst_port)
            if dst_p.ptype != BusType.AXIS:
                raise ValueError(
                    f"{s.dst_inst}.{dst_port} is not AXIS (got {dst_p.ptype.name})"
                )
            if dst_p.width and dst_p.width != 512:
                raise ValueError(
                    f"p2p_mbox.axis_out is 512-bit, but {s.dst_inst}.{dst_port} has width={dst_p.width}"
                )

            explicit_depth = getattr(s, "fifo_depth", None)
            fifo_depth = explicit_depth if explicit_depth is not None else default_out_fifo_depth
            entry = {
                "src_pin": f"{P2P_MBOX_INST}/axis_out",
                "dst_pin": f"{s.dst_inst}/{dst_port}",
                "net_name": f"{P2P_MBOX_INST}_axis_out_to_{s.dst_inst}_{dst_port}",
            }
            if fifo_depth:
                entry.update({
                    "fifo_depth": fifo_depth,
                    "fifo_name": "p2p_mbox_out_fifo",
                    "clock_pin": clock_pin,
                    "reset_pin": reset_pin,
                })
            p2p_streams.append(entry)
            out_connected = True
        else:
            p2p_port = _parse_p2p_endpoint(dst_ep)
            if p2p_port != "axis_in":
                raise ValueError(
                    f"p2p_mbox.{p2p_port} cannot be used as a stream sink in '{src_ep}:{dst_ep}'. "
                    "Use 'p2p_mbox.axis_in'."
                )
            if in_connected:
                raise ValueError("Duplicate stream_connect to p2p_mbox.axis_in")
            if s.src_inst not in instances:
                raise KeyError(
                    f"Unknown source instance '{s.src_inst}' in '{src_ep}:{dst_ep}'"
                )
            src_inst = instances[s.src_inst]
            src_port = _resolve_port_name(src_inst.kernel, s.src_port)
            src_p = src_inst.kernel.port(src_port)
            if src_p.ptype != BusType.AXIS:
                raise ValueError(
                    f"{s.src_inst}.{src_port} is not AXIS (got {src_p.ptype.name})"
                )
            if src_p.width and src_p.width != 512:
                raise ValueError(
                    f"p2p_mbox.axis_in is 512-bit, but {s.src_inst}.{src_port} has width={src_p.width}"
                )

            explicit_depth = getattr(s, "fifo_depth", None)
            entry = {
                "src_pin": f"{s.src_inst}/{src_port}",
                "dst_pin": f"{P2P_MBOX_INST}/axis_in",
                "net_name": f"{s.src_inst}_{src_port}_to_{P2P_MBOX_INST}_axis_in",
            }
            if explicit_depth:
                entry.update({
                    "fifo_depth": explicit_depth,
                    "fifo_name": "p2p_mbox_in_fifo",
                    "clock_pin": clock_pin,
                    "reset_pin": reset_pin,
                })
            p2p_streams.append(entry)
            in_connected = True

    enabled = out_connected or in_connected
    p2p_pl_addr = (
        build_p2p_pl_address_map(enabled)
        if str(shell_type).lower() == "compute"
        else []
    )
    if str(shell_type).lower() == "compute":
        assert_p2p_pl_window_spanned(p2p_pl_addr)

    return {
        "p2p_mbox_enabled": enabled,
        "p2p_mbox_inst": P2P_MBOX_INST,
        "p2p_mbox_vlnv": P2P_MBOX_VLNV,
        "p2p_mbox_out_connected": out_connected,
        "p2p_mbox_in_connected": in_connected,
        "p2p_mbox_streams": p2p_streams,
        "p2p_mbox_host_sources": [f"{P2P_MBOX_INST}/m_axi_host"] if enabled else [],
        "p2p_pl_anchor_name": P2P_ANCHOR_NAME,
        "p2p_pl_default_uram_ctrl": P2P_DEFAULT_URAM_CTRL,
        "p2p_pl_default_uram_mem": P2P_DEFAULT_URAM_MEM,
        "p2p_pl_addr": p2p_pl_addr,
        "streams_leftover": leftover,
    }
