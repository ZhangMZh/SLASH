// ##################################################################################################
//  The MIT License (MIT)
//  Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
//
//  p2p_mbox: 256 KiB True Dual-Port URAM Mailbox + 64B Doorbell + AXI4-Stream Dispatcher
//            + BRESP-Fenced Host/Peer Slave-Bridge Writeback Engine.
// ##################################################################################################

`timescale 1ns / 1ps

module p2p_mbox #(
    parameter integer C_S_AXI_ID_WIDTH        = 1,
    parameter integer C_S_AXI_ADDR_WIDTH      = 19, // 512 KiB aperture [0x0_0000 .. 0x7_FFFF]
    parameter integer C_S_AXI_DATA_WIDTH      = 512,
    parameter integer C_M_AXI_HOST_ID_WIDTH   = 1,
    parameter integer C_M_AXI_HOST_ADDR_WIDTH = 64,
    parameter integer C_M_AXI_HOST_DATA_WIDTH = 512,
    parameter [63:0]  C_M_AXI_HOST_BASE_ADDR  = 64'h0000_0080_0000_0000,
    parameter integer C_AXIS_DATA_WIDTH       = 512
) (
    input  wire                                  aclk,
    input  wire                                  aresetn,

    // -------------------------------------------------------------------------
    // S_AXI: 512-bit AXI4 Slave from PF3 BAR4 (S_P2P_PL_INI -> p2p_pl_noc -> p2p_pl_sc)
    //   0x0_0000 .. 0x3_FFFF : 256 KiB True Dual-Port URAM (Port A)
    //   0x4_0000 .. 0x4_003F : 64B Doorbell Register (write seq_id @ +0x38 triggers enqueue)
    //   0x4_0040 .. 0x4_007F : 64B Read-Only Diagnostic & Telemetry Block
    // -------------------------------------------------------------------------
    input  wire [((C_S_AXI_ID_WIDTH>0)?C_S_AXI_ID_WIDTH:1)-1:0] s_axi_awid,
    input  wire [C_S_AXI_ADDR_WIDTH-1:0]         s_axi_awaddr,
    input  wire [7:0]                            s_axi_awlen,
    input  wire [2:0]                            s_axi_awsize,
    input  wire [1:0]                            s_axi_awburst,
    input  wire                                  s_axi_awlock,
    input  wire [3:0]                            s_axi_awcache,
    input  wire [2:0]                            s_axi_awprot,
    input  wire [3:0]                            s_axi_awqos,
    input  wire                                  s_axi_awvalid,
    output wire                                  s_axi_awready,

    input  wire [C_S_AXI_DATA_WIDTH-1:0]         s_axi_wdata,
    input  wire [(C_S_AXI_DATA_WIDTH/8)-1:0]     s_axi_wstrb,
    input  wire                                  s_axi_wlast,
    input  wire                                  s_axi_wvalid,
    output wire                                  s_axi_wready,

    output reg  [((C_S_AXI_ID_WIDTH>0)?C_S_AXI_ID_WIDTH:1)-1:0] s_axi_bid,
    output wire [1:0]                            s_axi_bresp,
    output reg                                   s_axi_bvalid,
    input  wire                                  s_axi_bready,

    input  wire [((C_S_AXI_ID_WIDTH>0)?C_S_AXI_ID_WIDTH:1)-1:0] s_axi_arid,
    input  wire [C_S_AXI_ADDR_WIDTH-1:0]         s_axi_araddr,
    input  wire [7:0]                            s_axi_arlen,
    input  wire [2:0]                            s_axi_arsize,
    input  wire [1:0]                            s_axi_arburst,
    input  wire                                  s_axi_arlock,
    input  wire [3:0]                            s_axi_arcache,
    input  wire [2:0]                            s_axi_arprot,
    input  wire [3:0]                            s_axi_arqos,
    input  wire                                  s_axi_arvalid,
    output wire                                  s_axi_arready,

    output reg  [((C_S_AXI_ID_WIDTH>0)?C_S_AXI_ID_WIDTH:1)-1:0] s_axi_rid,
    output reg  [C_S_AXI_DATA_WIDTH-1:0]         s_axi_rdata,
    output wire [1:0]                            s_axi_rresp,
    output reg                                   s_axi_rlast,
    output reg                                   s_axi_rvalid,
    input  wire                                  s_axi_rready,

    // -------------------------------------------------------------------------
    // M_AXIS_OUT: 512-bit Master AXI-Stream to downstream kernel (axis_out)
    // -------------------------------------------------------------------------
    output wire [C_AXIS_DATA_WIDTH-1:0]          axis_out_tdata,
    output wire [(C_AXIS_DATA_WIDTH/8)-1:0]      axis_out_tkeep,
    output wire                                  axis_out_tlast,
    output wire                                  axis_out_tvalid,
    input  wire                                  axis_out_tready,

    // -------------------------------------------------------------------------
    // S_AXIS_IN: 512-bit Slave AXI-Stream from upstream kernel (axis_in)
    // -------------------------------------------------------------------------
    input  wire [C_AXIS_DATA_WIDTH-1:0]          axis_in_tdata,
    input  wire [(C_AXIS_DATA_WIDTH/8)-1:0]      axis_in_tkeep,
    input  wire                                  axis_in_tlast,
    input  wire                                  axis_in_tvalid,
    output wire                                  axis_in_tready,

    // -------------------------------------------------------------------------
    // M_AXI_HOST: 512-bit AXI4 Master to QDMA_SLAVE_BRIDGE_0 (0x80_0000_0000)
    // -------------------------------------------------------------------------
    output wire [C_M_AXI_HOST_ID_WIDTH-1:0]      m_axi_host_awid,
    output reg  [C_M_AXI_HOST_ADDR_WIDTH-1:0]    m_axi_host_awaddr,
    output reg  [7:0]                            m_axi_host_awlen,
    output reg  [2:0]                            m_axi_host_awsize,
    output wire [1:0]                            m_axi_host_awburst,
    output wire                                  m_axi_host_awlock,
    output wire [3:0]                            m_axi_host_awcache,
    output wire [2:0]                            m_axi_host_awprot,
    output wire [3:0]                            m_axi_host_awqos,
    output reg                                   m_axi_host_awvalid,
    input  wire                                  m_axi_host_awready,

    output reg  [C_M_AXI_HOST_DATA_WIDTH-1:0]    m_axi_host_wdata,
    output reg  [(C_M_AXI_HOST_DATA_WIDTH/8)-1:0] m_axi_host_wstrb,
    output reg                                   m_axi_host_wlast,
    output reg                                   m_axi_host_wvalid,
    input  wire                                  m_axi_host_wready,

    input  wire [C_M_AXI_HOST_ID_WIDTH-1:0]      m_axi_host_bid,
    input  wire [1:0]                            m_axi_host_bresp,
    input  wire                                  m_axi_host_bvalid,
    output wire                                  m_axi_host_bready,

    output wire [C_M_AXI_HOST_ID_WIDTH-1:0]      m_axi_host_arid,
    output wire [C_M_AXI_HOST_ADDR_WIDTH-1:0]    m_axi_host_araddr,
    output wire [7:0]                            m_axi_host_arlen,
    output wire [2:0]                            m_axi_host_arsize,
    output wire [1:0]                            m_axi_host_arburst,
    output wire                                  m_axi_host_arlock,
    output wire [3:0]                            m_axi_host_arcache,
    output wire [2:0]                            m_axi_host_arprot,
    output wire [3:0]                            m_axi_host_arqos,
    output wire                                  m_axi_host_arvalid,
    input  wire                                  m_axi_host_arready,

    input  wire [C_M_AXI_HOST_ID_WIDTH-1:0]      m_axi_host_rid,
    input  wire [C_M_AXI_HOST_DATA_WIDTH-1:0]    m_axi_host_rdata,
    input  wire [1:0]                            m_axi_host_rresp,
    input  wire                                  m_axi_host_rlast,
    input  wire                                  m_axi_host_rvalid,
    output wire                                  m_axi_host_rready
);

    localparam [63:0] MAGIC_VERSION = 64'h534C_4153_485F_4D31; // "SLASH_M1"
    localparam integer URAM_BYTES   = 262144;                  // 256 KiB
    localparam integer URAM_WORDS   = 4096;                    // 4096 x 64B

    wire rst = ~aresetn;

    // Tie off unused M_AXI_HOST Read channel (Posted Writes + BRESP only)
    assign m_axi_host_arid    = {C_M_AXI_HOST_ID_WIDTH{1'b0}};
    assign m_axi_host_araddr  = {C_M_AXI_HOST_ADDR_WIDTH{1'b0}};
    assign m_axi_host_arlen   = 8'd0;
    assign m_axi_host_arsize  = 3'd6;
    assign m_axi_host_arburst = 2'b01;
    assign m_axi_host_arlock  = 1'b0;
    assign m_axi_host_arcache = 4'b0011;
    assign m_axi_host_arprot  = 3'b000;
    assign m_axi_host_arqos   = 4'b0000;
    assign m_axi_host_arvalid = 1'b0;
    assign m_axi_host_rready  = 1'b1;

    assign m_axi_host_awid    = {C_M_AXI_HOST_ID_WIDTH{1'b0}};
    assign m_axi_host_awburst = 2'b01;   // INCR
    assign m_axi_host_awlock  = 1'b0;
    assign m_axi_host_awcache = 4'b0011; // Normal Non-cacheable Bufferable
    assign m_axi_host_awprot  = 3'b000;
    assign m_axi_host_awqos   = 4'b0000;
    assign m_axi_host_bready  = 1'b1;

    assign s_axi_bresp        = 2'b00;   // OKAY (never SLVERR on PCIe BAR!)
    assign s_axi_rresp        = 2'b00;   // OKAY
    assign axis_out_tkeep     = 64'hFFFF_FFFF_FFFF_FFFF;

    // Free-running 64-bit cycle counter
    reg [63:0] free_run_cycles;
    always @(posedge aclk) begin
        if (rst)
            free_run_cycles <= 64'd0;
        else
            free_run_cycles <= free_run_cycles + 64'd1;
    end

    // Telemetry & error counters
    reg [63:0] last_enqueued_seq;
    reg [63:0] last_consumed_seq;
    reg [63:0] last_completed_seq;
    reg [63:0] last_e2e_cycles;
    reg [31:0] err_overflow_cnt;
    reg [31:0] err_param_cnt;
    reg [15:0] last_bresp_err_cnt;

    // Forward declarations of status signals
    wire [4:0] mm2s_cmd_cnt;
    wire [4:0] s2mm_cmd_cnt;
    wire       mm2s_cmd_full;
    wire       s2mm_cmd_full;
    wire       aux_flag_full;
    reg        mm2s_busy;
    reg        s2mm_busy;
    reg [15:0] pending_bresp_cnt;

    // =========================================================================
    // 1. S_AXI Non-Blocking Write & Read FSM + 256 KiB True Dual-Port URAM
    // =========================================================================
    localparam [1:0] WR_IDLE = 2'd0,
                     WR_DATA = 2'd1,
                     WR_RESP = 2'd2;

    localparam integer S_ID_W = (C_S_AXI_ID_WIDTH > 0) ? C_S_AXI_ID_WIDTH : 1;

    reg [1:0]                   wr_state;
    reg [S_ID_W-1:0]            wr_id;
    reg [C_S_AXI_ADDR_WIDTH-1:0] wr_addr;
    reg [2:0]                   wr_size;

    localparam [1:0] RD_IDLE = 2'd0,
                     RD_WAIT1 = 2'd1,
                     RD_WAIT2 = 2'd2,
                     RD_SEND  = 2'd3;

    reg [1:0]                   rd_state;
    reg [S_ID_W-1:0]            rd_id;
    reg [C_S_AXI_ADDR_WIDTH-1:0] rd_addr;
    reg [7:0]                   rd_len;
    reg [2:0]                   rd_size;
    reg                         rd_is_uram;
    reg                         rd_is_db;
    reg                         rd_is_stat;

    // Arbitrate URAM Port A between S_AXI Write (priority, non-blocking) and S_AXI Read
    wire s_wr_beat     = (wr_state == WR_DATA) && s_axi_wvalid;
    wire s_wr_uram_hit = s_wr_beat && (wr_addr[C_S_AXI_ADDR_WIDTH-1:18] == {(C_S_AXI_ADDR_WIDTH-18){1'b0}});
    wire s_rd_uram_req = (rd_state == RD_WAIT1) && rd_is_uram && !s_wr_uram_hit;

    assign s_axi_awready = (wr_state == WR_IDLE);
    assign s_axi_wready  = (wr_state == WR_DATA);
    assign s_axi_arready = (rd_state == RD_IDLE);

    wire [11:0] uram_addra = s_wr_uram_hit ? wr_addr[17:6] : rd_addr[17:6];
    wire [63:0] uram_wea   = s_wr_uram_hit ? s_axi_wstrb   : 64'd0;
    wire [511:0] uram_douta;

    // Port B wires for MM2S
    reg  [11:0]  uram_addrb;
    wire [511:0] uram_doutb;

    xpm_memory_tdpram #(
        .ADDR_WIDTH_A            (12),
        .ADDR_WIDTH_B            (12),
        .AUTO_SLEEP_TIME         (0),
        .BYTE_WRITE_WIDTH_A      (8),
        .BYTE_WRITE_WIDTH_B      (8),
        .CASCADE_HEIGHT          (0),
        .CLOCKING_MODE           ("common_clock"),
        .ECC_MODE                ("no_ecc"),
        .MEMORY_INIT_FILE        ("none"),
        .MEMORY_INIT_PARAM       ("0"),
        .MEMORY_OPTIMIZATION     ("true"),
        .MEMORY_PRIMITIVE        ("ultra"),
        .MEMORY_SIZE             (URAM_BYTES * 8), // 2,097,152 bits = 256 KiB
        .MESSAGE_CONTROL         (0),
        .READ_DATA_WIDTH_A       (512),
        .READ_DATA_WIDTH_B       (512),
        .READ_LATENCY_A          (2),
        .READ_LATENCY_B          (2),
        .READ_RESET_VALUE_A      ("0"),
        .READ_RESET_VALUE_B      ("0"),
        .RST_MODE_A              ("SYNC"),
        .RST_MODE_B              ("SYNC"),
        .SIM_ASSERT_CHK          (0),
        .USE_EMBEDDED_CONSTRAINT (0),
        .USE_MEM_INIT            (0),
        .WAKEUP_TIME             ("disable_sleep"),
        .WRITE_DATA_WIDTH_A      (512),
        .WRITE_DATA_WIDTH_B      (512),
        .WRITE_MODE_A            ("no_change"),
        .WRITE_MODE_B            ("no_change")
    ) u_uram_256k (
        .dbiterra ( ),
        .dbiterrb ( ),
        .douta    (uram_douta),
        .doutb    (uram_doutb),
        .sbiterra ( ),
        .sbiterrb ( ),
        .addra    (uram_addra),
        .addrb    (uram_addrb),
        .clka     (aclk),
        .clkb     (aclk),
        .dina     (s_axi_wdata),
        .dinb     (512'd0),
        .ena      (1'b1),
        .enb      (1'b1),
        .injectdbiterra (1'b0),
        .injectdbiterrb (1'b0),
        .injectsbiterra (1'b0),
        .injectsbiterrb (1'b0),
        .regcea   (1'b1),
        .regceb   (1'b1),
        .rsta     (rst),
        .rstb     (rst),
        .sleep    (1'b0),
        .wea      (uram_wea),
        .web      (64'd0)
    );

    // Doorbell shadow register (0x004_0000 .. 0x004_003F)
    localparam [C_S_AXI_ADDR_WIDTH-7:0] DB_LINE_IDX   = 'h1000;
    localparam [C_S_AXI_ADDR_WIDTH-7:0] STAT_LINE_IDX = 'h1001;

    reg [511:0] db_reg;
    wire        s_wr_db_hit = s_wr_beat && (wr_addr[C_S_AXI_ADDR_WIDTH-1:6] == DB_LINE_IDX);

    // Combinational next Doorbell state for atomic single-beat or multi-beat trigger
    reg [511:0] db_next;
    integer bi;
    always @(*) begin
        db_next = db_reg;
        if (s_wr_db_hit) begin
            for (bi = 0; bi < 64; bi = bi + 1) begin
                if (s_axi_wstrb[bi])
                    db_next[bi*8 +: 8] = s_axi_wdata[bi*8 +: 8];
            end
        end
    end

    wire [31:0] db_slot_off    = db_next[31:0];
    wire [31:0] db_tx_bytes    = db_next[63:32];
    wire [31:0] db_rx_bytes    = db_next[95:64];
    wire [31:0] db_item_cnt    = db_next[127:96];
    wire [63:0] db_dst_off     = db_next[191:128];
    wire [63:0] db_flag_off    = db_next[255:192];
    wire [63:0] db_flags       = db_next[319:256];
    wire [63:0] db_cons_off    = db_next[383:320];
    wire [63:0] db_err_off     = db_next[447:384];
    wire [63:0] db_seq_id      = db_next[511:448];

    // Trigger when MSB byte of seq_id (+0x3F -> wstrb[63]) is written
    wire db_trigger_raw = s_wr_db_hit && s_axi_wstrb[63];
    wire db_clear_err   = db_trigger_raw && db_flags[3];
    wire db_has_cmd     = db_trigger_raw && (db_seq_id != 64'd0);

    wire db_param_ok = (db_slot_off[5:0] == 6'd0) &&
                       (db_tx_bytes[5:0] == 6'd0) &&
                       (db_rx_bytes[5:0] == 6'd0) &&
                       (db_rx_bytes[31:22] == 10'd0) &&
                       (db_dst_off[5:0]  == 6'd0) &&
                       (db_flag_off[2:0] == 3'd0) &&
                       (!db_flags[1] || ((db_cons_off[2:0] == 3'd0) && (db_cons_off < 64'h0000_0001_0000_0000))) &&
                       (db_flag_off < 64'h0000_0001_0000_0000) &&
                       (({1'b0, db_dst_off} + {33'd0, db_rx_bytes}) <= 65'h0_0001_0000_0000) &&
                       (({1'b0, db_slot_off} + {1'b0, db_tx_bytes}) <= 33'd262144) &&
                       ((db_tx_bytes != 32'd0) || (db_rx_bytes != 32'd0));

    wire cmd_fifo_any_full = mm2s_cmd_full || s2mm_cmd_full;
    wire cmd_push_valid    = db_has_cmd && db_param_ok && !cmd_fifo_any_full;
    wire cmd_err_param     = db_has_cmd && !db_param_ok;
    wire cmd_err_overflow  = db_has_cmd && db_param_ok && cmd_fifo_any_full;

    // Auxiliary 8B write queue (for optional consumed_seq and error-code reporting)
    reg         aux_push;
    reg [127:0] aux_push_din; // {offset[63:0], value[63:0]}
    reg         mm2s_cons_req;
    reg [63:0]  mm2s_cons_off;
    reg [63:0]  mm2s_cons_seq;

    // S_AXI Write state machine
    always @(posedge aclk) begin
        if (rst) begin
            wr_state          <= WR_IDLE;
            wr_id             <= {S_ID_W{1'b0}};
            wr_addr           <= {C_S_AXI_ADDR_WIDTH{1'b0}};
            wr_size           <= 3'd6;
            s_axi_bid         <= {S_ID_W{1'b0}};
            s_axi_bvalid      <= 1'b0;
            db_reg            <= 512'd0;
            last_enqueued_seq <= 64'd0;
            err_param_cnt     <= 32'd0;
            err_overflow_cnt  <= 32'd0;
        end else begin
            if (db_clear_err) begin
                err_param_cnt    <= 32'd0;
                err_overflow_cnt <= 32'd0;
            end
            if (s_wr_db_hit)
                db_reg <= db_next;
            if (cmd_push_valid)
                last_enqueued_seq <= db_seq_id;
            if (cmd_err_param)
                err_param_cnt <= err_param_cnt + 32'd1;
            if (cmd_err_overflow)
                err_overflow_cnt <= err_overflow_cnt + 32'd1;

            case (wr_state)
                WR_IDLE: begin
                    if (s_axi_awvalid) begin
                        wr_id    <= s_axi_awid;
                        wr_addr  <= s_axi_awaddr;
                        wr_size  <= s_axi_awsize;
                        wr_state <= WR_DATA;
                    end
                end
                WR_DATA: begin
                    if (s_axi_wvalid) begin
                        wr_addr <= wr_addr + ({{(C_S_AXI_ADDR_WIDTH-1){1'b0}}, 1'b1} << wr_size);
                        if (s_axi_wlast) begin
                            s_axi_bid    <= wr_id;
                            s_axi_bvalid <= 1'b1;
                            wr_state     <= WR_RESP;
                        end
                    end
                end
                WR_RESP: begin
                    if (s_axi_bready) begin
                        s_axi_bvalid <= 1'b0;
                        wr_state     <= WR_IDLE;
                    end
                end
                default: wr_state <= WR_IDLE;
            endcase
        end
    end

    // Diagnostic 512-bit snapshot (0x004_0040 .. 0x004_007F)
    wire [511:0] stat_word = {
        free_run_cycles,                                     // +0x78 [511:448]
        last_e2e_cycles,                                     // +0x70 [447:384]
        {14'd0, s2mm_busy, mm2s_busy,
         3'd0, s2mm_cmd_cnt[4:0], 3'd0, mm2s_cmd_cnt[4:0],
         pending_bresp_cnt[15:0], last_bresp_err_cnt[15:0]}, // +0x68 [383:320]
        {err_overflow_cnt, err_param_cnt},                   // +0x60 [319:256]
        last_completed_seq,                                  // +0x58 [255:192]
        last_consumed_seq,                                   // +0x50 [191:128]
        last_enqueued_seq,                                   // +0x48 [127:64]
        MAGIC_VERSION                                        // +0x40 [63:0]
    };

    // S_AXI Read state machine (supports URAM readback, Doorbell readback, Telemetry read)
    always @(posedge aclk) begin
        if (rst) begin
            rd_state     <= RD_IDLE;
            rd_id        <= {S_ID_W{1'b0}};
            rd_addr      <= {C_S_AXI_ADDR_WIDTH{1'b0}};
            rd_len       <= 8'd0;
            rd_size      <= 3'd6;
            rd_is_uram   <= 1'b0;
            rd_is_db     <= 1'b0;
            rd_is_stat   <= 1'b0;
            s_axi_rid    <= {S_ID_W{1'b0}};
            s_axi_rdata  <= 512'd0;
            s_axi_rlast  <= 1'b0;
            s_axi_rvalid <= 1'b0;
        end else begin
            case (rd_state)
                RD_IDLE: begin
                    if (s_axi_arvalid) begin
                        rd_id      <= s_axi_arid;
                        rd_addr    <= s_axi_araddr;
                        rd_len     <= s_axi_arlen;
                        rd_size    <= s_axi_arsize;
                        rd_is_uram <= (s_axi_araddr[C_S_AXI_ADDR_WIDTH-1:18] == {(C_S_AXI_ADDR_WIDTH-18){1'b0}});
                        rd_is_db   <= (s_axi_araddr[C_S_AXI_ADDR_WIDTH-1:6]  == DB_LINE_IDX);
                        rd_is_stat <= (s_axi_araddr[C_S_AXI_ADDR_WIDTH-1:6]  == STAT_LINE_IDX);
                        rd_state   <= (s_axi_araddr[C_S_AXI_ADDR_WIDTH-1:18] == {(C_S_AXI_ADDR_WIDTH-18){1'b0}}) ? RD_WAIT1 : RD_SEND;
                    end
                end
                RD_WAIT1: begin
                    // Wait until Port A is not being written by S_AXI Write on this cycle
                    if (s_rd_uram_req)
                        rd_state <= RD_WAIT2;
                end
                RD_WAIT2: begin
                    // 2-cycle URAM Port A read latency completes at end of RD_WAIT2
                    rd_state <= RD_SEND;
                end
                RD_SEND: begin
                    if (!s_axi_rvalid) begin
                        s_axi_rid    <= rd_id;
                        s_axi_rdata  <= rd_is_uram ? uram_douta :
                                        rd_is_db   ? db_reg     :
                                        rd_is_stat ? stat_word  : 512'd0;
                        s_axi_rlast  <= (rd_len == 8'd0);
                        s_axi_rvalid <= 1'b1;
                    end else if (s_axi_rready) begin
                        s_axi_rvalid <= 1'b0;
                        if (rd_len == 8'd0) begin
                            s_axi_rlast <= 1'b0;
                            rd_state    <= RD_IDLE;
                        end else begin
                            rd_len <= rd_len - 8'd1;
                            begin : calc_next_rd
                                reg [C_S_AXI_ADDR_WIDTH-1:0] nxt;
                                nxt        = rd_addr + ({{(C_S_AXI_ADDR_WIDTH-1){1'b0}}, 1'b1} << rd_size);
                                rd_addr    <= nxt;
                                rd_is_uram <= (nxt[C_S_AXI_ADDR_WIDTH-1:18] == {(C_S_AXI_ADDR_WIDTH-18){1'b0}});
                                rd_is_db   <= (nxt[C_S_AXI_ADDR_WIDTH-1:6]  == DB_LINE_IDX);
                                rd_is_stat <= (nxt[C_S_AXI_ADDR_WIDTH-1:6]  == STAT_LINE_IDX);
                                rd_state   <= (nxt[C_S_AXI_ADDR_WIDTH-1:18] == {(C_S_AXI_ADDR_WIDTH-18){1'b0}}) ? RD_WAIT1 : RD_SEND;
                            end
                        end
                    end
                end
                default: rd_state <= RD_IDLE;
            endcase
        end
    end

    // =========================================================================
    // 2. Command FIFOs (16-deep FWFT) for MM2S and S2MM
    // =========================================================================
    // MM2S cmd width = 12 (slot_word) + 16 (tx_beats) + 16 (rx_beats) + 32 (item_cnt)
    //                + 64 (flags) + 64 (cons_off) + 64 (seq_id) = 268 bits
    wire [267:0] mm2s_cmd_din = {
        db_seq_id,             // [267:204] 64b
        db_cons_off,           // [203:140] 64b
        db_flags,              // [139:76]  64b
        db_item_cnt,           // [75:44]   32b
        db_rx_bytes[21:6],     // [43:28]   16b (rx_beats)
        db_tx_bytes[21:6],     // [27:12]   16b (tx_beats, up to 4096)
        db_slot_off[17:6]      // [11:0]    12b (slot_word, 0..4095)
    };
    wire [267:0] mm2s_cmd_dout;
    wire         mm2s_cmd_empty;
    wire         mm2s_cmd_pop;

    xpm_fifo_sync #(
        .DOUT_RESET_VALUE    ("0"),
        .ECC_MODE            ("no_ecc"),
        .FIFO_MEMORY_TYPE    ("distributed"),
        .FIFO_READ_LATENCY   (0),
        .FIFO_WRITE_DEPTH    (16),
        .FULL_RESET_VALUE    (0),
        .READ_DATA_WIDTH     (268),
        .READ_MODE           ("fwft"),
        .SIM_ASSERT_CHK      (0),
        .USE_ADV_FEATURES    ("0404"),
        .WAKEUP_TIME         (0),
        .WRITE_DATA_WIDTH    (268),
        .WR_DATA_COUNT_WIDTH (5),
        .RD_DATA_COUNT_WIDTH (5)
    ) u_mm2s_cmd_fifo (
        .almost_empty (), .almost_full (), .data_valid (), .dbiterr (), .sbiterr (),
        .overflow (), .underflow (), .prog_empty (), .prog_full (), .wr_ack (),
        .wr_rst_busy (), .rd_rst_busy (),
        .dout          (mm2s_cmd_dout),
        .empty         (mm2s_cmd_empty),
        .full          (mm2s_cmd_full),
        .rd_data_count (mm2s_cmd_cnt),
        .wr_data_count (),
        .din           (mm2s_cmd_din),
        .injectdbiterr (1'b0),
        .injectsbiterr (1'b0),
        .rd_en         (mm2s_cmd_pop),
        .rst           (rst),
        .sleep         (1'b0),
        .wr_clk        (aclk),
        .wr_en         (cmd_push_valid)
    );

    // S2MM cmd width = 64 (start_cycle) + 64 (seq_id) + 64 (flag_off) + 64 (dst_off)
    //                + 1 (loopback) + 16 (rx_beats) = 273 bits
    wire [272:0] s2mm_cmd_din = {
        free_run_cycles,       // [272:209] 64b
        db_seq_id,             // [208:145] 64b
        db_flag_off,           // [144:81]  64b
        db_dst_off,            // [80:17]   64b
        db_flags[2],           // [16]      1b (loopback_bypass)
        db_rx_bytes[21:6]      // [15:0]    16b (rx_beats)
    };
    wire [272:0] s2mm_cmd_dout;
    wire         s2mm_cmd_empty;
    wire         s2mm_cmd_pop;

    xpm_fifo_sync #(
        .DOUT_RESET_VALUE    ("0"),
        .ECC_MODE            ("no_ecc"),
        .FIFO_MEMORY_TYPE    ("distributed"),
        .FIFO_READ_LATENCY   (0),
        .FIFO_WRITE_DEPTH    (16),
        .FULL_RESET_VALUE    (0),
        .READ_DATA_WIDTH     (273),
        .READ_MODE           ("fwft"),
        .SIM_ASSERT_CHK      (0),
        .USE_ADV_FEATURES    ("0404"),
        .WAKEUP_TIME         (0),
        .WRITE_DATA_WIDTH    (273),
        .WR_DATA_COUNT_WIDTH (5),
        .RD_DATA_COUNT_WIDTH (5)
    ) u_s2mm_cmd_fifo (
        .almost_empty (), .almost_full (), .data_valid (), .dbiterr (), .sbiterr (),
        .overflow (), .underflow (), .prog_empty (), .prog_full (), .wr_ack (),
        .wr_rst_busy (), .rd_rst_busy (),
        .dout          (s2mm_cmd_dout),
        .empty         (s2mm_cmd_empty),
        .full          (s2mm_cmd_full),
        .rd_data_count (s2mm_cmd_cnt),
        .wr_data_count (),
        .din           (s2mm_cmd_din),
        .injectdbiterr (1'b0),
        .injectsbiterr (1'b0),
        .rd_en         (s2mm_cmd_pop),
        .rst           (rst),
        .sleep         (1'b0),
        .wr_clk        (aclk),
        .wr_en         (cmd_push_valid)
    );

    // =========================================================================
    // 3. MM2S Engine: URAM Port B (II=1) -> FWFT Output/Loopback Stream FIFO
    // =========================================================================
    localparam [1:0] MM2S_IDLE   = 2'd0,
                     MM2S_HEADER = 2'd1,
                     MM2S_STREAM = 2'd2,
                     MM2S_DRAIN  = 2'd3;

    reg [1:0]   mm2s_state;
    reg [11:0]  m_slot_word;
    reg [15:0]  m_target_beats;
    reg [15:0]  m_tx_beats_orig;
    reg [15:0]  m_beats_issued;
    reg [15:0]  m_cur_slot_off;
    reg [31:0]  m_item_cnt;
    reg [63:0]  m_flags;
    reg [63:0]  m_cons_off;
    reg [63:0]  m_seq_id;

    // 3-stage pipeline tracker (1 addr reg + 2 URAM Port B read stages) -> 32-deep FWFT stream FIFO
    reg         uram_p1_valid, uram_p2_valid, uram_p3_valid;
    reg         uram_p1_last,  uram_p2_last,  uram_p3_last;
    reg         uram_p1_lb,    uram_p2_lb,    uram_p3_lb;
    reg         hdr_push_valid;
    reg [511:0] hdr_push_data;
    reg         hdr_push_last;

    wire [5:0]   mm2s_fifo_cnt;
    wire         mm2s_fifo_empty;
    wire         mm2s_fifo_full;
    wire [513:0] mm2s_fifo_dout; // {is_loopback, tlast, tdata[511:0]}
    wire         mm2s_fifo_pop;

    wire         mm2s_fifo_wr_en = hdr_push_valid || uram_p3_valid;
    wire [513:0] mm2s_fifo_din   = hdr_push_valid
                                 ? {1'b0, hdr_push_last, hdr_push_data}
                                 : {uram_p3_lb, uram_p3_last, uram_doutb};

    wire [5:0] mm2s_inflight = mm2s_fifo_cnt + {5'd0, uram_p1_valid} + {5'd0, uram_p2_valid} + {5'd0, uram_p3_valid};
    wire       mm2s_can_issue = (mm2s_inflight < 6'd25);

    xpm_fifo_sync #(
        .DOUT_RESET_VALUE    ("0"),
        .ECC_MODE            ("no_ecc"),
        .FIFO_MEMORY_TYPE    ("distributed"),
        .FIFO_READ_LATENCY   (0),
        .FIFO_WRITE_DEPTH    (32),
        .FULL_RESET_VALUE    (0),
        .READ_DATA_WIDTH     (514),
        .READ_MODE           ("fwft"),
        .SIM_ASSERT_CHK      (0),
        .USE_ADV_FEATURES    ("0404"),
        .WAKEUP_TIME         (0),
        .WRITE_DATA_WIDTH    (514),
        .WR_DATA_COUNT_WIDTH (6),
        .RD_DATA_COUNT_WIDTH (6)
    ) u_mm2s_stream_fifo (
        .almost_empty (), .almost_full (), .data_valid (), .dbiterr (), .sbiterr (),
        .overflow (), .underflow (), .prog_empty (), .prog_full (), .wr_ack (),
        .wr_rst_busy (), .rd_rst_busy (),
        .dout          (mm2s_fifo_dout),
        .empty         (mm2s_fifo_empty),
        .full          (mm2s_fifo_full),
        .rd_data_count (mm2s_fifo_cnt),
        .wr_data_count (),
        .din           (mm2s_fifo_din),
        .injectdbiterr (1'b0),
        .injectsbiterr (1'b0),
        .rd_en         (mm2s_fifo_pop),
        .rst           (rst),
        .sleep         (1'b0),
        .wr_clk        (aclk),
        .wr_en         (mm2s_fifo_wr_en)
    );

    wire mm2s_head_is_lb = mm2s_fifo_dout[513];
    wire s2mm_lb_ready;

    assign axis_out_tvalid = !mm2s_fifo_empty && !mm2s_head_is_lb;
    assign axis_out_tdata  = mm2s_fifo_dout[511:0];
    assign axis_out_tlast  = mm2s_fifo_dout[512];
    assign mm2s_fifo_pop   = !mm2s_fifo_empty && (mm2s_head_is_lb ? s2mm_lb_ready : axis_out_tready);
    assign mm2s_cmd_pop    = (mm2s_state == MM2S_IDLE) && !mm2s_cmd_empty;

    always @(posedge aclk) begin
        if (rst) begin
            mm2s_state        <= MM2S_IDLE;
            mm2s_busy         <= 1'b0;
            uram_addrb        <= 12'd0;
            uram_p1_valid     <= 1'b0;
            uram_p2_valid     <= 1'b0;
            uram_p3_valid     <= 1'b0;
            uram_p1_last      <= 1'b0;
            uram_p2_last      <= 1'b0;
            uram_p3_last      <= 1'b0;
            uram_p1_lb        <= 1'b0;
            uram_p2_lb        <= 1'b0;
            uram_p3_lb        <= 1'b0;
            hdr_push_valid    <= 1'b0;
            hdr_push_data     <= 512'd0;
            hdr_push_last     <= 1'b0;
            m_slot_word       <= 12'd0;
            m_target_beats    <= 16'd0;
            m_tx_beats_orig   <= 16'd0;
            m_beats_issued    <= 16'd0;
            m_cur_slot_off    <= 16'd0;
            m_item_cnt        <= 32'd0;
            m_flags           <= 64'd0;
            m_cons_off        <= 64'd0;
            m_seq_id          <= 64'd0;
            last_consumed_seq <= 64'd0;
            mm2s_cons_req     <= 1'b0;
            mm2s_cons_off     <= 64'd0;
            mm2s_cons_seq     <= 64'd0;
        end else begin
            hdr_push_valid <= 1'b0;
            mm2s_cons_req  <= 1'b0;

            // Advance 3-stage URAM Port B read pipeline
            uram_p3_valid <= uram_p2_valid;
            uram_p3_last  <= uram_p2_last;
            uram_p3_lb    <= uram_p2_lb;
            uram_p2_valid <= uram_p1_valid;
            uram_p2_last  <= uram_p1_last;
            uram_p2_lb    <= uram_p1_lb;
            uram_p1_valid <= 1'b0;

            case (mm2s_state)
                MM2S_IDLE: begin
                    mm2s_busy <= 1'b0;
                    if (!mm2s_cmd_empty) begin
                        mm2s_busy       <= 1'b1;
                        m_slot_word     <= mm2s_cmd_dout[11:0];
                        m_tx_beats_orig <= mm2s_cmd_dout[27:12];
                        // In loopback_bypass (bit 2), emit rx_beats (cycling through tx_beats if rx > tx)
                        m_target_beats  <= mm2s_cmd_dout[76 + 2] ? mm2s_cmd_dout[43:28] : mm2s_cmd_dout[27:12];
                        m_item_cnt      <= mm2s_cmd_dout[75:44];
                        m_flags         <= mm2s_cmd_dout[139:76];
                        m_cons_off      <= mm2s_cmd_dout[203:140];
                        m_seq_id        <= mm2s_cmd_dout[267:204];
                        m_beats_issued  <= 16'd0;
                        m_cur_slot_off  <= 16'd0;

                        if (mm2s_cmd_dout[76 + 0] && !mm2s_cmd_dout[76 + 2]) begin
                            mm2s_state <= MM2S_HEADER;
                        end else if ((mm2s_cmd_dout[76 + 2] ? mm2s_cmd_dout[43:28] : mm2s_cmd_dout[27:12]) == 16'd0) begin
                            mm2s_state <= MM2S_DRAIN;
                        end else begin
                            mm2s_state <= MM2S_STREAM;
                        end
                    end
                end
                MM2S_HEADER: begin
                    if (mm2s_can_issue && !uram_p3_valid) begin
                        hdr_push_valid <= 1'b1;
                        hdr_push_data  <= {256'd0, m_seq_id, m_flags, m_item_cnt,
                                           {10'd0, m_target_beats, 6'd0},
                                           {10'd0, m_tx_beats_orig, 6'd0},
                                           {14'd0, m_slot_word, 6'd0}};
                        hdr_push_last  <= (m_target_beats == 16'd0);
                        mm2s_state     <= (m_target_beats == 16'd0) ? MM2S_DRAIN : MM2S_STREAM;
                    end
                end
                MM2S_STREAM: begin
                    if (mm2s_can_issue) begin
                        uram_addrb     <= m_slot_word + m_cur_slot_off[11:0];
                        if ((m_tx_beats_orig <= 16'd1) || ((m_cur_slot_off + 16'd1) >= m_tx_beats_orig))
                            m_cur_slot_off <= 16'd0;
                        else
                            m_cur_slot_off <= m_cur_slot_off + 16'd1;
                        uram_p1_valid  <= 1'b1;
                        uram_p1_last   <= (m_beats_issued + 16'd1 == m_target_beats);
                        uram_p1_lb     <= m_flags[2];
                        m_beats_issued <= m_beats_issued + 16'd1;
                        if (m_beats_issued + 16'd1 == m_target_beats)
                            mm2s_state <= MM2S_DRAIN;
                    end
                end
                MM2S_DRAIN: begin
                    // Wait until all beats of this command have exited the URAM read pipeline into the stream FIFO
                    if (!uram_p1_valid && !uram_p2_valid && !uram_p3_valid) begin
                        last_consumed_seq <= m_seq_id;
                        if (m_flags[1]) begin
                            mm2s_cons_req <= 1'b1;
                            mm2s_cons_off <= m_cons_off;
                            mm2s_cons_seq <= m_seq_id;
                        end
                        mm2s_busy  <= 1'b0;
                        mm2s_state <= MM2S_IDLE;
                    end
                end
                default: mm2s_state <= MM2S_IDLE;
            endcase
        end
    end

    // Auxiliary 8B Flag Queue (consumed_seq & parameter/overflow error flags)
    wire         aux_flag_empty;
    wire [127:0] aux_flag_dout;
    wire         aux_flag_pop;

    wire err_report_req = (cmd_err_param || cmd_err_overflow) && (db_err_off != 64'd0) && (db_err_off[2:0] == 3'd0);
    wire [63:0] err_report_val = cmd_err_param ? 64'hDEAD_BEEF_0000_0001 : 64'hDEAD_BEEF_0000_0002;

    // Buffer 1-cycle collision if err_report_req and mm2s_cons_req coincide
    reg        pend_cons_req;
    reg [63:0] pend_cons_off;
    reg [63:0] pend_cons_seq;

    always @(posedge aclk) begin
        if (rst) begin
            aux_push      <= 1'b0;
            aux_push_din  <= 128'd0;
            pend_cons_req <= 1'b0;
            pend_cons_off <= 64'd0;
            pend_cons_seq <= 64'd0;
        end else begin
            aux_push <= 1'b0;
            if (err_report_req) begin
                aux_push     <= !aux_flag_full;
                aux_push_din <= {db_err_off, err_report_val};
                if (mm2s_cons_req) begin
                    pend_cons_req <= 1'b1;
                    pend_cons_off <= mm2s_cons_off;
                    pend_cons_seq <= mm2s_cons_seq;
                end
            end else if (mm2s_cons_req) begin
                aux_push     <= !aux_flag_full;
                aux_push_din <= {mm2s_cons_off, mm2s_cons_seq};
            end else if (pend_cons_req && !aux_flag_full) begin
                aux_push      <= 1'b1;
                aux_push_din  <= {pend_cons_off, pend_cons_seq};
                pend_cons_req <= 1'b0;
            end
        end
    end

    xpm_fifo_sync #(
        .DOUT_RESET_VALUE    ("0"),
        .ECC_MODE            ("no_ecc"),
        .FIFO_MEMORY_TYPE    ("distributed"),
        .FIFO_READ_LATENCY   (0),
        .FIFO_WRITE_DEPTH    (16),
        .FULL_RESET_VALUE    (0),
        .READ_DATA_WIDTH     (128),
        .READ_MODE           ("fwft"),
        .SIM_ASSERT_CHK      (0),
        .USE_ADV_FEATURES    ("0000"),
        .WAKEUP_TIME         (0),
        .WRITE_DATA_WIDTH    (128)
    ) u_aux_flag_fifo (
        .almost_empty (), .almost_full (), .data_valid (), .dbiterr (), .sbiterr (),
        .overflow (), .underflow (), .prog_empty (), .prog_full (), .wr_ack (),
        .wr_rst_busy (), .rd_rst_busy (), .rd_data_count (), .wr_data_count (),
        .dout          (aux_flag_dout),
        .empty         (aux_flag_empty),
        .full          (aux_flag_full),
        .din           (aux_push_din),
        .injectdbiterr (1'b0),
        .injectsbiterr (1'b0),
        .rd_en         (aux_flag_pop),
        .rst           (rst),
        .sleep         (1'b0),
        .wr_clk        (aclk),
        .wr_en         (aux_push)
    );

    // =========================================================================
    // 4. S2MM Engine: 512-deep RX Burst Buffer + M_AXI_HOST + Strict BRESP Fence
    // =========================================================================
    // Buffer incoming stream beats in a 512-deep (32 KiB) XPM FIFO so full 256B
    // AXI4 bursts launch without W-channel bubbles.
    wire [9:0]   rx_fifo_cnt;
    wire         rx_fifo_empty;
    wire         rx_fifo_full;
    wire [511:0] rx_fifo_dout;
    wire         rx_fifo_pop;

    reg          s2mm_active_lb;
    reg [15:0]   s2mm_rx_accept_rem;
    wire         s2mm_accepting = (s2mm_rx_accept_rem != 16'd0) && !rx_fifo_full;

    assign axis_in_tready = s2mm_accepting && !s2mm_active_lb;
    assign s2mm_lb_ready  = s2mm_accepting &&  s2mm_active_lb;

    wire         rx_fifo_wr_en = s2mm_active_lb
                               ? (!mm2s_fifo_empty && mm2s_head_is_lb && s2mm_accepting)
                               : (axis_in_tvalid && s2mm_accepting);
    wire [511:0] rx_fifo_din   = s2mm_active_lb ? mm2s_fifo_dout[511:0] : axis_in_tdata;

    xpm_fifo_sync #(
        .DOUT_RESET_VALUE    ("0"),
        .ECC_MODE            ("no_ecc"),
        .FIFO_MEMORY_TYPE    ("auto"),
        .FIFO_READ_LATENCY   (0),
        .FIFO_WRITE_DEPTH    (512),
        .FULL_RESET_VALUE    (0),
        .READ_DATA_WIDTH     (512),
        .READ_MODE           ("fwft"),
        .SIM_ASSERT_CHK      (0),
        .USE_ADV_FEATURES    ("0404"),
        .WAKEUP_TIME         (0),
        .WRITE_DATA_WIDTH    (512),
        .WR_DATA_COUNT_WIDTH (10),
        .RD_DATA_COUNT_WIDTH (10)
    ) u_rx_data_fifo (
        .almost_empty (), .almost_full (), .data_valid (), .dbiterr (), .sbiterr (),
        .overflow (), .underflow (), .prog_empty (), .prog_full (), .wr_ack (),
        .wr_rst_busy (), .rd_rst_busy (),
        .dout          (rx_fifo_dout),
        .empty         (rx_fifo_empty),
        .full          (rx_fifo_full),
        .rd_data_count (rx_fifo_cnt),
        .wr_data_count (),
        .din           (rx_fifo_din),
        .injectdbiterr (1'b0),
        .injectsbiterr (1'b0),
        .rd_en         (rx_fifo_pop),
        .rst           (rst),
        .sleep         (1'b0),
        .wr_clk        (aclk),
        .wr_en         (rx_fifo_wr_en)
    );

    localparam [2:0] S2MM_IDLE       = 3'd0,
                     S2MM_PLAN_BURST = 3'd1,
                     S2MM_SEND_DATA  = 3'd2,
                     S2MM_WAIT_BRESP = 3'd3,
                     S2MM_SEND_FLAG  = 3'd4,
                     S2MM_WAIT_FLAG  = 3'd5,
                     S2MM_SEND_AUX   = 3'd6;

    reg [2:0]   s2mm_state;
    reg [63:0]  s_start_cycle;
    reg [63:0]  s_seq_id;
    reg [63:0]  s_flag_off;
    reg [63:0]  s_cur_dst_off;
    reg [15:0]  s_rem_wr_beats;
    reg [2:0]   s_burst_beats;
    reg [2:0]   s_w_beats_rem;
    reg         s_data_w_active;
    reg         s_single_w_active;
    reg [511:0] s_single_wdata;
    reg [63:0]  s_single_wstrb;
    reg         s_aux_return_to_plan;

    // Next burst length (max 4 beats = 256B, never crossing a 4 KiB = 64-beat boundary)
    wire [6:0] beats_to_4k   = 7'd64 - {1'b0, s_cur_dst_off[11:6]};
    wire [2:0] max_4k_capped = (beats_to_4k >= 7'd4) ? 3'd4 : beats_to_4k[2:0];
    wire [2:0] planned_beats = (s_rem_wr_beats >= {13'd0, max_4k_capped})
                             ? max_4k_capped : s_rem_wr_beats[2:0];

    // Drive M_AXI_HOST W channel cleanly from FWFT rx_fifo during data bursts, or single-beat reg for flags
    always @(*) begin
        if (s_data_w_active) begin
            m_axi_host_wvalid = 1'b1;
            m_axi_host_wdata  = rx_fifo_dout;
            m_axi_host_wstrb  = 64'hFFFF_FFFF_FFFF_FFFF;
            m_axi_host_wlast  = (s_w_beats_rem == 3'd1);
        end else if (s_single_w_active) begin
            m_axi_host_wvalid = 1'b1;
            m_axi_host_wdata  = s_single_wdata;
            m_axi_host_wstrb  = s_single_wstrb;
            m_axi_host_wlast  = 1'b1;
        end else begin
            m_axi_host_wvalid = 1'b0;
            m_axi_host_wdata  = 512'd0;
            m_axi_host_wstrb  = 64'd0;
            m_axi_host_wlast  = 1'b0;
        end
    end

    wire host_aw_fire = m_axi_host_awvalid && m_axi_host_awready;
    wire host_w_fire  = m_axi_host_wvalid  && m_axi_host_wready;
    wire host_b_fire  = m_axi_host_bvalid  && m_axi_host_bready;

    assign rx_fifo_pop  = s_data_w_active && m_axi_host_wready;
    assign s2mm_cmd_pop = (s2mm_state == S2MM_IDLE) && aux_flag_empty && !s2mm_cmd_empty;
    assign aux_flag_pop = ((s2mm_state == S2MM_IDLE) && !aux_flag_empty) ||
                          ((s2mm_state == S2MM_PLAN_BURST) && !aux_flag_empty &&
                           ((s_rem_wr_beats == 16'd0) || (rx_fifo_cnt < {7'd0, planned_beats})));

    always @(posedge aclk) begin
        if (rst) begin
            s2mm_state           <= S2MM_IDLE;
            s2mm_busy            <= 1'b0;
            s2mm_active_lb       <= 1'b0;
            s2mm_rx_accept_rem   <= 16'd0;
            m_axi_host_awaddr    <= 64'd0;
            m_axi_host_awlen     <= 8'd0;
            m_axi_host_awsize    <= 3'd6;
            m_axi_host_awvalid   <= 1'b0;
            pending_bresp_cnt    <= 16'd0;
            last_bresp_err_cnt   <= 16'd0;
            last_completed_seq   <= 64'd0;
            last_e2e_cycles      <= 64'd0;
            s_start_cycle        <= 64'd0;
            s_seq_id             <= 64'd0;
            s_flag_off           <= 64'd0;
            s_cur_dst_off        <= 64'd0;
            s_rem_wr_beats       <= 16'd0;
            s_burst_beats        <= 3'd0;
            s_w_beats_rem        <= 3'd0;
            s_data_w_active      <= 1'b0;
            s_single_w_active    <= 1'b0;
            s_single_wdata       <= 512'd0;
            s_single_wstrb       <= 64'd0;
            s_aux_return_to_plan <= 1'b0;
        end else begin
            // Track incoming stream acceptance count per command
            if (rx_fifo_wr_en)
                s2mm_rx_accept_rem <= s2mm_rx_accept_rem - 16'd1;

            // Track outstanding BRESPs across all M_AXI_HOST writes
            case ({host_aw_fire, host_b_fire})
                2'b10: pending_bresp_cnt <= pending_bresp_cnt + 16'd1;
                2'b01: pending_bresp_cnt <= pending_bresp_cnt - 16'd1;
                default: ;
            endcase

            if (host_b_fire && (m_axi_host_bresp != 2'b00)) begin
                if (db_clear_err)
                    last_bresp_err_cnt <= 16'd1;
                else
                    last_bresp_err_cnt <= last_bresp_err_cnt + 16'd1;
            end else if (db_clear_err) begin
                last_bresp_err_cnt <= 16'd0;
            end

            case (s2mm_state)
                S2MM_IDLE: begin
                    s2mm_busy <= 1'b0;
                    if (!aux_flag_empty) begin
                        s_aux_return_to_plan <= 1'b0;
                        m_axi_host_awaddr    <= C_M_AXI_HOST_BASE_ADDR + {aux_flag_dout[127:67], 3'd0};
                        m_axi_host_awlen     <= 8'd0;
                        m_axi_host_awsize    <= 3'd3;
                        m_axi_host_awvalid   <= 1'b1;
                        s_single_wdata       <= {8{aux_flag_dout[63:0]}};
                        s_single_wstrb       <= 64'hFF << ({3'd0, aux_flag_dout[69:67]} * 8);
                        s_single_w_active    <= 1'b1;
                        s2mm_state           <= S2MM_SEND_AUX;
                    end else if (!s2mm_cmd_empty) begin
                        s2mm_busy          <= 1'b1;
                        s2mm_rx_accept_rem <= s2mm_cmd_dout[15:0];
                        s2mm_active_lb     <= s2mm_cmd_dout[16];
                        s_cur_dst_off      <= s2mm_cmd_dout[80:17];
                        s_flag_off         <= s2mm_cmd_dout[144:81];
                        s_seq_id           <= s2mm_cmd_dout[208:145];
                        s_start_cycle      <= s2mm_cmd_dout[272:209];
                        s_rem_wr_beats     <= s2mm_cmd_dout[15:0];
                        s2mm_state         <= S2MM_PLAN_BURST;
                    end
                end

                S2MM_PLAN_BURST: begin
                    if (s_rem_wr_beats == 16'd0) begin
                        if (!aux_flag_empty) begin
                            s_aux_return_to_plan <= 1'b1;
                            m_axi_host_awaddr    <= C_M_AXI_HOST_BASE_ADDR + {aux_flag_dout[127:67], 3'd0};
                            m_axi_host_awlen     <= 8'd0;
                            m_axi_host_awsize    <= 3'd3;
                            m_axi_host_awvalid   <= 1'b1;
                            s_single_wdata       <= {8{aux_flag_dout[63:0]}};
                            s_single_wstrb       <= 64'hFF << ({3'd0, aux_flag_dout[69:67]} * 8);
                            s_single_w_active    <= 1'b1;
                            s2mm_state           <= S2MM_SEND_AUX;
                        end else begin
                            s2mm_state <= S2MM_WAIT_BRESP;
                        end
                    end else if (rx_fifo_cnt >= {7'd0, planned_beats}) begin
                        s_burst_beats      <= planned_beats;
                        s_w_beats_rem      <= planned_beats;
                        s_data_w_active    <= 1'b1;
                        m_axi_host_awaddr  <= C_M_AXI_HOST_BASE_ADDR + s_cur_dst_off;
                        m_axi_host_awlen   <= {5'd0, planned_beats - 3'd1};
                        m_axi_host_awsize  <= 3'd6;
                        m_axi_host_awvalid <= 1'b1;
                        s2mm_state         <= S2MM_SEND_DATA;
                    end else if (!aux_flag_empty) begin
                        s_aux_return_to_plan <= 1'b1;
                        m_axi_host_awaddr    <= C_M_AXI_HOST_BASE_ADDR + {aux_flag_dout[127:67], 3'd0};
                        m_axi_host_awlen     <= 8'd0;
                        m_axi_host_awsize    <= 3'd3;
                        m_axi_host_awvalid   <= 1'b1;
                        s_single_wdata       <= {8{aux_flag_dout[63:0]}};
                        s_single_wstrb       <= 64'hFF << ({3'd0, aux_flag_dout[69:67]} * 8);
                        s_single_w_active    <= 1'b1;
                        s2mm_state           <= S2MM_SEND_AUX;
                    end
                end

                S2MM_SEND_DATA: begin
                    if (host_aw_fire)
                        m_axi_host_awvalid <= 1'b0;
                    if (host_w_fire) begin
                        if (s_w_beats_rem == 3'd1) begin
                            s_data_w_active <= 1'b0;
                            s_w_beats_rem   <= 3'd0;
                        end else begin
                            s_w_beats_rem   <= s_w_beats_rem - 3'd1;
                        end
                    end
                    if ((!m_axi_host_awvalid || host_aw_fire) &&
                        (!s_data_w_active || (host_w_fire && (s_w_beats_rem == 3'd1)))) begin
                        s_cur_dst_off  <= s_cur_dst_off  + ({58'd0, s_burst_beats} << 6);
                        s_rem_wr_beats <= s_rem_wr_beats - {13'd0, s_burst_beats};
                        s2mm_state     <= S2MM_PLAN_BURST;
                    end
                end

                S2MM_WAIT_BRESP: begin
                    // STRICT ORDERING FENCE: Wait until EVERY prior data/aux burst BRESP has arrived!
                    if ((pending_bresp_cnt == 16'd0) ||
                        ((pending_bresp_cnt == 16'd1) && host_b_fire)) begin
                        m_axi_host_awaddr  <= C_M_AXI_HOST_BASE_ADDR + {s_flag_off[63:3], 3'd0};
                        m_axi_host_awlen   <= 8'd0;
                        m_axi_host_awsize  <= 3'd3;
                        m_axi_host_awvalid <= 1'b1;
                        s_single_wdata     <= {8{s_seq_id}};
                        s_single_wstrb     <= 64'hFF << ({3'd0, s_flag_off[5:3]} * 8);
                        s_single_w_active  <= 1'b1;
                        s2mm_state         <= S2MM_SEND_FLAG;
                    end
                end

                S2MM_SEND_FLAG: begin
                    if (host_aw_fire)
                        m_axi_host_awvalid <= 1'b0;
                    if (host_w_fire)
                        s_single_w_active <= 1'b0;
                    if ((!m_axi_host_awvalid || host_aw_fire) &&
                        (!s_single_w_active  || host_w_fire)) begin
                        s2mm_state <= S2MM_WAIT_FLAG;
                    end
                end

                S2MM_WAIT_FLAG: begin
                    if ((pending_bresp_cnt == 16'd0) ||
                        ((pending_bresp_cnt == 16'd1) && host_b_fire)) begin
                        last_completed_seq <= s_seq_id;
                        last_e2e_cycles    <= free_run_cycles - s_start_cycle;
                        s2mm_busy          <= 1'b0;
                        s2mm_state         <= S2MM_IDLE;
                    end
                end

                S2MM_SEND_AUX: begin
                    if (host_aw_fire)
                        m_axi_host_awvalid <= 1'b0;
                    if (host_w_fire)
                        s_single_w_active <= 1'b0;
                    if ((!m_axi_host_awvalid || host_aw_fire) &&
                        (!s_single_w_active  || host_w_fire)) begin
                        s2mm_state <= s_aux_return_to_plan ? S2MM_PLAN_BURST : S2MM_IDLE;
                    end
                end

                default: s2mm_state <= S2MM_IDLE;
            endcase
        end
    end

endmodule
