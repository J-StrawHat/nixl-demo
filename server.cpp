#include "nixl.h"
#include "util.h"
#include <cuda_runtime.h>

using namespace demo;

inline void ensureCudaSuccess(cudaError_t status, const char *what) {
    if (status != cudaSuccess) {
        std::string message = std::string(what) + " failed with CUDA error: " +
                              cudaGetErrorString(status);
        throw std::runtime_error(message);
    }
}


int main(int argc, char **argv) {
    DemoOptions opts;
    int parseResult = handleParsing(argc, argv,
                                     /*requireRemoteIp=*/false,
                                     "nixl-demo-server", opts,
                                     makeUsagePrinter(argv[0], std::nullopt));
    if (parseResult >= 0) {
        return parseResult;
    }

    try {
        nixlAgentConfig cfg(/*use_prog_thread=*/true,
                            /*use_listen_thread=*/true,
                            opts.port);
        nixlAgent agent(opts.agentName, cfg);

        nixl_b_params_t initParams;
        nixl_mem_list_t supportedMems;
        ensureSuccess(agent.getPluginParams("UCX", supportedMems, initParams), "getPluginParams(UCX)");

        nixlBackendH *backend = nullptr;
        ensureSuccess(agent.createBackend("UCX", initParams, backend), "createBackend(UCX)");

        nixl_opt_args_t optArgs;
        optArgs.backends.push_back(backend);

        void *hostBuffer = nullptr;
        if (posix_memalign(&hostBuffer, 64, opts.bytes) != 0) {
            throw std::runtime_error("posix_memalign failed");
        }
        std::memset(hostBuffer, 0, opts.bytes);

        int deviceId = 0;
        cudaError_t deviceStatus = cudaGetDevice(&deviceId);
        if (deviceStatus == cudaErrorInvalidDevice || deviceStatus == cudaErrorNoDevice) {
            ensureCudaSuccess(cudaSetDevice(0), "cudaSetDevice");
            deviceId = 0;
        } else {
            ensureCudaSuccess(deviceStatus, "cudaGetDevice");
        }

        void *gpuBuffer = nullptr;
        ensureCudaSuccess(cudaMalloc(&gpuBuffer, opts.bytes), "cudaMalloc");
        ensureCudaSuccess(cudaMemset(gpuBuffer, 0, opts.bytes), "cudaMemset");

        nixl_reg_dlist_t regList(VRAM_SEG);
        nixlBlobDesc region;
        region.addr = reinterpret_cast<uintptr_t>(gpuBuffer);
        region.len = opts.bytes;
        region.devId = deviceId;
        regList.addDesc(region);

        ensureSuccess(agent.registerMem(regList, &optArgs), "registerMem");

        std::cout << "[server] Agent: " << opts.agentName
                  << ", UCX buffer @ 0x" << std::hex << region.addr << std::dec
                  << " size " << formatBytes(opts.bytes) << std::endl;

        std::cout << "[server] Listening for metadata on port " << opts.port
                  << "\n[server] GPU buffer @ 0x" << std::hex << region.addr << std::dec
                  << " (device " << deviceId << ")"
                  << "\n[server] Waiting for UCX transfer..." << std::endl;

        nixl_notifs_t notifications;
        std::string remoteAgent;
        auto *bytes = static_cast<uint8_t *>(hostBuffer);

        while (true) {
            nixl_status_t ret = agent.getNotifs(notifications, &optArgs);
            ensureSuccess(ret, "getNotifs");

            bool gotUpdate = false;
            for (auto &entry : notifications) {
                if (!entry.second.empty()) {
                    remoteAgent = entry.first;
                    std::cout << "[server] Notification from " << remoteAgent
                              << ": " << entry.second.front() << std::endl;
                    entry.second.clear();
                    gotUpdate = true;
                }
            }
            notifications.clear();

            if (gotUpdate) {
                break;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        ensureCudaSuccess(cudaMemcpy(hostBuffer,
                                     gpuBuffer,
                                     opts.bytes,
                                     cudaMemcpyDeviceToHost),
                          "cudaMemcpyDeviceToHost");

        size_t nonZeroCount = 0;
        for (size_t i = 0; i < opts.bytes; ++i) {
            if (bytes[i] != 0) {
                ++nonZeroCount;
            }
        }

        std::cout << "[server] Received " << nonZeroCount
                  << " non-zero bytes. First 16 bytes: ";
        size_t preview = std::min<size_t>(16, opts.bytes);
        for (size_t i = 0; i < preview; ++i) {
            std::cout << std::hex << std::setw(2) << std::setfill('0')
                      << static_cast<int>(bytes[i]) << (i + 1 == preview ? "" : " ");
        }
        std::cout << std::dec << std::setfill(' ') << std::endl;

        ensureSuccess(agent.deregisterMem(regList, &optArgs), "deregisterMem");

        if (!remoteAgent.empty()) {
            agent.invalidateRemoteMD(remoteAgent);
        }

        ensureCudaSuccess(cudaFree(gpuBuffer), "cudaFree");
        std::free(hostBuffer);

        std::cout << "[server] Cleanup complete." << std::endl;
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << "Server error: " << ex.what() << std::endl;
    }

    return 1;
}
