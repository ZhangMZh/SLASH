# ##################################################################################################
#  The MIT License (MIT)
#  Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
#
#  Package p2p_mbox_v1_0 as a Vivado IP-XACT core in linker/slashkit/resources/base/common/iprepo/
# ##################################################################################################

set ip_dir  [file dirname [file normalize [info script]]]
set work_dir [file join $ip_dir ".pkg_proj"]

file delete -force $work_dir [file join $ip_dir "component.xml"] [file join $ip_dir "xgui"]

create_project pkg_p2p_mbox $work_dir -part xcv80-lsva4737-2MHP-e-S -force
set_property XPM_LIBRARIES {XPM_CDC XPM_MEMORY XPM_FIFO} [current_project]

add_files -norecurse [file join $ip_dir "src" "p2p_mbox.v"]
update_compile_order -fileset sources_1

ipx::package_project -root_dir $ip_dir -vendor user.org -library user -taxonomy /UserIP -import_files -set_current false
set core [ipx::open_core [file join $ip_dir "component.xml"]]

set_property vendor              {user.org}    $core
set_property library             {user}        $core
set_property name                {p2p_mbox}    $core
set_property version             {1.0}         $core
set_property display_name        {p2p_mbox_v1_0} $core
set_property description         {256 KiB True Dual-Port URAM P2P Mailbox + Doorbell + AXI4-Stream + Slave Bridge Writeback} $core
set_property supported_families  {versal Production} $core
set_property xpm_libraries       {XPM_CDC XPM_MEMORY XPM_FIFO} $core

# Clock & Reset associations
ipx::associate_bus_interfaces -busif s_axi      -clock aclk $core
ipx::associate_bus_interfaces -busif m_axi_host -clock aclk $core
ipx::associate_bus_interfaces -busif axis_out   -clock aclk $core
ipx::associate_bus_interfaces -busif axis_in    -clock aclk $core

set rst_bif [ipx::get_bus_interfaces aresetn -of_objects $core]
if {$rst_bif ne ""} {
    set pol_p [ipx::get_bus_parameters POLARITY -of_objects $rst_bif]
    if {$pol_p eq ""} {
        set pol_p [ipx::add_bus_parameter POLARITY $rst_bif]
    }
    set_property value ACTIVE_LOW $pol_p
}

set s_axi_bif [ipx::get_bus_interfaces s_axi -of_objects $core]

# Expose 512 KiB (0x0008_0000) S_AXI memory map [0x0_0000..0x3_FFFF URAM + 0x4_0000 Doorbell/Diag];
# p2p_pl_window_anchor sits at 0x203_07FF_0000 (64 KiB) so p2p_pl_noc spans 128 MiB in every RM.
set mmap [ipx::get_memory_maps s_axi -of_objects $core]
if {$mmap eq ""} {
    set mmap [ipx::add_memory_map s_axi $core]
    set_property slave_memory_map_ref s_axi $s_axi_bif
}
set ablk [ipx::get_address_blocks reg0 -of_objects $mmap]
if {$ablk eq ""} {
    set ablk [lindex [ipx::get_address_blocks -of_objects $mmap] 0]
}
if {$ablk eq ""} {
    set ablk [ipx::add_address_block reg0 $mmap]
}
set_property base_address 0       $ablk
set_property range        524288  $ablk
set_property width        512     $ablk
set_property usage        memory  $ablk

ipx::create_xgui_files $core
ipx::update_checksums  $core
ipx::check_integrity   $core
ipx::save_core         $core

close_project
file delete -force $work_dir
puts "SUCCESS: Packaged user.org:user:p2p_mbox:1.0 in $ip_dir"
