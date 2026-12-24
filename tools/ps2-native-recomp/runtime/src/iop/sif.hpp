#pragma once
#include <cstdio>

#include <cstdint>
#include <functional>

namespace ps2::state {
class Stream;
}

namespace ps2::sif {

void state(ps2::state::Stream &s);

using HleServer = std::function<bool(std::uint32_t method, std::uint32_t args, std::uint32_t args_size, std::uint32_t ret, std::uint32_t ret_size)>;

void reset();
std::uint32_t get_reg(std::uint32_t reg);
void set_reg(std::uint32_t reg, std::uint32_t value);
std::uint32_t set_dma(std::uint32_t transfers, std::uint32_t count);
int dma_stat(std::uint32_t id);
void packet_processed();
void pump();
void dump();
// PS2_IOP_PROFILE: the guest RPC servers (server data, id, function, receive buffer), one line each, into the profile
void list_guest_servers(std::FILE *f);

// the pad lock (sif.cpp): the IOP's DMA writes into the game's pad buffer are held and written at the next vblank
void set_pad_buffer(std::uint32_t ee_addr, std::uint32_t size);
void commit_pad_writes();  // latch_pads, once a frame
bool pad_writes_held();
void drop_pad_writes();    // a state was loaded (it holds none)

void register_hle_server(std::uint32_t id, HleServer server);
void complete_call(std::uint32_t id);

}
