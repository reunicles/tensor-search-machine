# SPDX-License-Identifier: BSD-2-Clause
# Place, route and time the eight multipliers, for a 1 GHz clock.
set P $::env(KIT)
foreach f [glob $P/lib/NLDM/*_RVT_TT_nldm_2*.lib*] { if {![string match *FAKE* $f] && ![string match *250407* $f]} { read_liberty $f } }
read_lef $P/lef/asap7_tech_1x_201209.lef
read_lef $P/lef/asap7sc7p5t_28_R_1x_220121a.lef
read_verilog netlist.v
link_design lane
create_clock -name clk -period 1000 [get_ports clk]
set_clock_uncertainty 20 [get_clocks clk]
set_input_delay 200 -clock clk [get_ports {a* b*}]
set_output_delay 200 -clock clk [all_outputs]
set_dont_use {*x1p*_ASAP7* *xp*_ASAP7* SDF* ICG*}
initialize_floorplan -utilization 65 -aspect_ratio 1 -core_space 1 -site asap7sc7p5t
source $P/openRoad/make_tracks.tcl
tapcell -distance 25 -tapcell_master TAPCELL_ASAP7_75t_R -endcap_master TAPCELL_ASAP7_75t_R
source $P/openRoad/pdn/global_connect.tcl
source $P/openRoad/pdn/grid_strategy-M1-M2-M5-M6.tcl
pdngen
source $P/setRC.tcl
set_routing_layers -signal M2-M7 -clock M4-M7
set_global_routing_layer_adjustment M2-M7 0.25
place_pins -hor_layers M4 -ver_layers M5
global_placement -density 0.70
estimate_parasitics -placement
repair_design
detailed_placement
repair_clock_inverters
clock_tree_synthesis -root_buf BUFx4_ASAP7_75t_R -buf_list BUFx4_ASAP7_75t_R -sink_clustering_enable
set_propagated_clock [all_clocks]
estimate_parasitics -placement
repair_timing -setup -setup_margin 0
repair_timing -hold
detailed_placement
check_placement -verbose
global_route -guide_file route.guide -congestion_iterations 50
write_db groute.odb
estimate_parasitics -global_routing
puts "== after global routing"
report_worst_slack -max
report_worst_slack -min
report_tns
report_design_area
report_power
detailed_route -output_drc drc.rpt -droute_end_iter 40 -bottom_routing_layer M2 -top_routing_layer M7 -verbose 1
filler_placement {FILLERxp5_ASAP7_75t_R FILLER_ASAP7_75t_R DECAPx1_ASAP7_75t_R DECAPx2_ASAP7_75t_R DECAPx4_ASAP7_75t_R DECAPx6_ASAP7_75t_R DECAPx10_ASAP7_75t_R}
global_connect
write_db final.odb
write_def final.def
write_verilog final.v
extract_parasitics -ext_model_file $P/rcx_patterns.rules
write_spef final.spef
read_spef final.spef
puts "== final"
report_worst_slack -max
report_worst_slack -min
report_checks -path_delay max
report_design_area
report_power
