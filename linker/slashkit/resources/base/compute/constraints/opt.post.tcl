# (c) Copyright 2024, Advanced Micro Devices, Inc.
#
# Permission is hereby granted, free of charge, to any person obtaining a
# copy of this software and associated documentation files (the "Software"),
# to deal in the Software without restriction, including without limitation
# the rights to use, copy, modify, merge, publish, distribute, sublicense,
# and/or sell copies of the Software, and to permit persons to whom the
# Software is furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
# THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
# FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
# DEALINGS IN THE SOFTWARE.
############################################################

# Compute-only platform: no DCMAC/QSFP GT or clock pin constraints.
# Add any compute-only post-opt constraints here once the design is finalised.

set_property bitstream.general.npiDmaMode Yes [current_design]
set_property bitstream.general.compress true [current_design]

# Reduce dual-port HBM read arbitration burst weight from 8 BL4 (256 B) to 2 BL4 (64 B):
#   [25:21] IDLE_TO       = 4  (0x800000)
#   [20]    STRICT_MODE   = 0
#   [19:15] WGT_VC_RD_PT1 = 2  (0x010000)
#   [14:10] WGT_VC_RD_PT0 = 2  (0x000800)
#   [9:5]   WGT_VC_WR_PT1 = 8  (0x000100)
#   [4:0]   WGT_VC_WR_PT0 = 8  (0x000008)
#   => 26'h0810908 (0x00810908 vs default 0x00842108)
#
# Remap 8-High HBM2e Stack ID (SID0, sd_ba[4]) from byte_addr[13] (8 KiB) to byte_addr[28] (256 MiB)
# by swapping sd_ba[4] (13 -> 28) and sd_a[14] (28 -> 13), avoiding HBMMC_TCCDR=3 (+1 cycle) rank-switch
# read bubbles across dual-port accesses on the same Pseudo-Channel:
#   BANKADDR_MAP_0: sd_ba[0..4] = [11, 12, 5, 29, 28] => 32'h1C74530B (vs default 32'h0D74530B)
#   ROWADDR_MAP_2 : sd_a[10..15] with sd_a[14] = 13   => 32'h00D6DA65 (vs default 32'h01C6DA65)
set hbm_mc_cells [get_cells -hierarchical -filter {REF_NAME == HBM_MC}]
if {[llength $hbm_mc_cells] != 16} {
  return -code error "ERROR: Expected 16 HBM_MC cells in compute shell, found [llength $hbm_mc_cells]."
}
set sample_mc [lindex $hbm_mc_cells 0]
puts "INFO: Before HBM_MC override ($sample_mc): PORT=[get_property HBMMC_NA0_PORT_CONTROL $sample_mc] BANK0=[get_property HBMMC_NA0_BANKADDR_MAP_0 $sample_mc] ROW2=[get_property HBMMC_NA0_ROWADDR_MAP_2 $sample_mc]"
set_property HBMMC_NA0_PORT_CONTROL   26'h0810908  $hbm_mc_cells
set_property HBMMC_NA1_PORT_CONTROL   26'h0810908  $hbm_mc_cells
set_property HBMMC_NA0_BANKADDR_MAP_0 32'h1C74530B $hbm_mc_cells
set_property HBMMC_NA1_BANKADDR_MAP_0 32'h1C74530B $hbm_mc_cells
set_property HBMMC_NA0_ROWADDR_MAP_2  32'h00D6DA65 $hbm_mc_cells
set_property HBMMC_NA1_ROWADDR_MAP_2  32'h00D6DA65 $hbm_mc_cells
puts "INFO: After  HBM_MC override ([llength $hbm_mc_cells] cells): PORT=[get_property HBMMC_NA0_PORT_CONTROL $sample_mc] BANK0=[get_property HBMMC_NA0_BANKADDR_MAP_0 $sample_mc] ROW2=[get_property HBMMC_NA0_ROWADDR_MAP_2 $sample_mc]"
