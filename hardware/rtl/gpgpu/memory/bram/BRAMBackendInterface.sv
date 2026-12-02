interface BRAMBackendInterface;

    import gpu_pkg::*;
    import MemorySubsystemPkg::*;

    // Requester handshake
    logic cand;
    logic take;

    // Response handshake
    logic accept;

    // Read data: every BRAM port's output (the same for every requester),
    // and whether a port holds this requester's load, and which one.
    word_t [BRAM_PORTS-1:0] port_rdata;
    logic owns;
    bram_port_t port;

    modport requester (
        output cand,
        output take,

        input accept,
        input port_rdata,
        input owns,
        input port
    );

    modport responder (
        input cand,
        input take,

        output accept,
        output port_rdata,
        output owns,
        output port
    );

endinterface
