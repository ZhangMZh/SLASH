# Ultra-Low-Latency Bidirectional P2P Mailbox Example (`08_p2p_mbox`)

Demonstrates the compute-shell symmetric Posted Write P2P subsystem using:
- **Forward path (Host / Peer GPU -> FPGA)**: `PF3 BAR4` (`0x203_0000_0000`) mapped to the dynamic-region `256 KiB` True Dual-Port URAM Mailbox + 64B Doorbell controller (`p2p_mbox`), streaming `512-bit` AXI4-Stream packets at `II=1` into free-running user kernels (`p2p_mbox.axis_out` -> `p2p_mbox.axis_in`).
- **Return path (FPGA -> Host DMA Ring / Peer Memory)**: `p2p_mbox` writes result payloads over `QDMA_SLAVE_BRIDGE_0` (`0x80_0000_0000`) in 256B bursts and emits an 8B `completed_seq` flag strictly after all payload `BRESP` acknowledgments arrive.

## Build Host Application

### CPU + Host DMA Ring (Default)
```bash
cmake -S . -B build
cmake --build build -j16
./build/08_p2p_mbox --self-test
# On V80 hardware with static_shell_compute + p2p_mbox_hw.vbin loaded:
sudo ./build/08_p2p_mbox --dev /dev/slash_ctl0 --iters 100000
```

### Peer GPU via ROCm HIP (Optional)
```bash
cmake -S . -B build_hip -DUSE_HIP=ON -DCMAKE_HIP_COMPILER=/opt/rocm/llvm/bin/clang++
cmake --build build_hip -j16
./build_hip/08_p2p_mbox --self-test
```

### Peer GPU via CUDA (Optional)
```bash
cmake -S . -B build_cuda -DUSE_CUDA=ON
cmake --build build_cuda -j16
sudo ./build_cuda/08_p2p_mbox --dev /dev/slash_ctl0 --iters 100000
```

## Build Hardware / Simulation `.vbin`
```bash
source /path/to/Vitis/2025.1/settings64.sh
cmake -S . -B build_hw -DSLASH_ENABLE_HW_TARGETS=ON
cmake --build build_hw --target p2p_mbox_sim -j16
cmake --build build_hw --target p2p_mbox_hw  -j16
```
