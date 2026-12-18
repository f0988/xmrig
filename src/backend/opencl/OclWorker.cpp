/* XMRig
 * Copyright (c) 2018-2020 SChernykh   <https://github.com/SChernykh>
 * Copyright (c) 2016-2020 XMRig       <https://github.com/xmrig>, <support@xmrig.com>
 *
 *   This program is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program. If not, see <http://www.gnu.org/licenses/>.
 */


#include "backend/opencl/OclWorker.h"
#include "backend/common/Tags.h"
#include "backend/opencl/runners/OclCnRunner.h"
#include "backend/opencl/runners/tools/OclSharedData.h"
#include "backend/opencl/runners/tools/OclSharedState.h"
#include "base/io/log/Log.h"
#include "base/tools/Alignment.h"
#include "base/tools/Chrono.h"
#include "core/Miner.h"
#include "crypto/common/Nonce.h"
#include "net/JobResults.h"


#ifdef XMRIG_ALGO_RANDOMX
#   include "backend/opencl/runners/OclRxJitRunner.h"
#   include "backend/opencl/runners/OclRxVmRunner.h"
#endif

#ifdef XMRIG_ALGO_KAWPOW
#   include "backend/opencl/runners/OclKawPowRunner.h"
#endif

#include <cassert>
#include <stdexcept>
#include <thread>


namespace xmrig {


std::atomic<bool> OclWorker::ready;


static inline bool isReady()    { return !Nonce::isPaused() && OclWorker::ready; }


static inline void printError(size_t id, const char *error)
{
    LOG_ERR("%s" RED_S " thread " RED_BOLD("#%zu") RED_S " failed with error " RED_BOLD("%s"), ocl_tag(), id, error);
}


static uint32_t laneCount(const OclLaunchData &data)
{
    if (data.device.vendorId() == OCL_VENDOR_AMD || data.device.computeUnits() < 2) {
        return 1;
    }

    const auto family = data.algorithm.family();
    if (family != Algorithm::RANDOM_X && !data.algorithm.isCN()) {
        return 1;
    }

    const uint32_t worksize = data.thread.worksize();
    if (worksize == 0) {
        return 1;
    }

    // RX kernels have reqd_work_group_size(64) and therefore need a multiple of 64.
    // CN kernels use WORKSIZE (8 by default) as their work-group size.
    const uint32_t unit = family == Algorithm::RANDOM_X ? 64U : worksize;
    const uint32_t minIntensity = family == Algorithm::RANDOM_X ? 64U : (worksize * 2U);
    const uint32_t intensity = data.thread.intensity();

    for (uint32_t lanes = 4; lanes > 1; --lanes) {
        if ((intensity % (lanes * unit)) == 0 && (intensity / lanes) >= minIntensity) {
            return lanes;
        }
    }

    return 1;
}


} // namespace xmrig



xmrig::OclWorker::OclWorker(size_t id, const OclLaunchData &data) :
    GpuWorker(id, data.affinity, -1, data.device.index()),
    m_algorithm(data.algorithm),
    m_miner(data.miner),
    m_sharedData(OclSharedState::get(data.device.index()))
{
    const uint32_t lanes = laneCount(data);
    const OclThread thread = lanes > 1 ? data.thread.split(lanes) : data.thread;

    m_laneData.reserve(lanes);
    for (uint32_t i = 0; i < lanes; ++i) {
        m_laneData.emplace_back(new OclLaunchData(data, thread));
    }

    try {
        for (const auto &lane : m_laneData) {
            IOclRunner *runner = createRunner(id, *lane);
            if (!runner) {
                if (m_algorithm.family() == Algorithm::ARGON2) {
                    return;
                }

                throw std::runtime_error("OpenCL runner is not available for this algorithm");
            }

            m_runners.push_back(runner);
            runner->init();
            runner->build();
        }
    }
    catch (std::exception &ex) {
        printError(id, ex.what());

        for (auto *runner : m_runners) {
            delete runner;
        }

        m_runners.clear();
        return;
    }

    m_laneOffsets.reserve(m_runners.size());
    size_t offset = 0;
    for (auto *runner : m_runners) {
        m_laneOffsets.push_back(offset);
        offset += runner->roundSize();
    }
}


xmrig::OclWorker::~OclWorker()
{
    for (auto *runner : m_runners) {
        delete runner;
    }
}


void xmrig::OclWorker::jobEarlyNotification(const Job &job)
{
    for (auto *runner : m_runners) {
        runner->jobEarlyNotification(job);
    }
}


bool xmrig::OclWorker::selfTest()
{
    return !m_runners.empty();
}


size_t xmrig::OclWorker::intensity() const
{
    size_t total = 0;
    for (auto *runner : m_runners) {
        total += runner->roundSize();
    }

    return total;
}


void xmrig::OclWorker::start()
{
    if (m_runners.empty()) {
        return;
    }

    std::vector<cl_uint> results(m_runners.size() * 0x100);

    while (Nonce::sequence(Nonce::OPENCL) > 0) {
        if (!isReady()) {
            m_sharedData.setResumeCounter(0);

            do {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            while (!isReady() && Nonce::sequence(Nonce::OPENCL) > 0);

            if (Nonce::sequence(Nonce::OPENCL) == 0) {
                break;
            }

            m_sharedData.resumeDelay(id());

            if (!consumeJob()) {
                return;
            }
        }

        while (!Nonce::isOutdated(Nonce::OPENCL, m_job.sequence())) {
            m_sharedData.adjustDelay(id());

            const uint64_t t = Chrono::steadyMSecs();

            try {
                if (m_runners.size() > 1) {
                    const uint32_t nonce = readUnaligned(m_job.nonce());

                    for (size_t i = 0; i < m_runners.size(); ++i) {
                        m_runners[i]->submit(nonce + static_cast<uint32_t>(m_laneOffsets[i]), m_job.nonceOffset());
                    }

                    for (size_t i = 0; i < m_runners.size(); ++i) {
                        cl_uint *result = &results[i * 0x100];
                        m_runners[i]->collect(result);
                        if (result[0xFF] > 0) {
                            JobResults::submit(m_job.currentJob(), result, result[0xFF], m_deviceIndex);
                        }
                    }
                }
                else {
                    cl_uint *result = results.data();
                    m_runners[0]->run(readUnaligned(m_job.nonce()), m_job.nonceOffset(), result);
                    if (result[0xFF] > 0) {
                        JobResults::submit(m_job.currentJob(), result, result[0xFF], m_deviceIndex);
                    }
                }
            }
            catch (std::exception &ex) {
                printError(id(), ex.what());

                return;
            }

            if (!Nonce::isOutdated(Nonce::OPENCL, m_job.sequence()) && !m_job.nextRound(1, intensity())) {
                JobResults::done(m_job.currentJob());
            }

            storeStats(t);
        }

        if (isReady() && !consumeJob()) {
            return;
        }
    }
}


bool xmrig::OclWorker::consumeJob()
{
    if (Nonce::sequence(Nonce::OPENCL) == 0) {
        return false;
    }

    m_job.add(m_miner->job(), intensity(), Nonce::OPENCL);

    try {
        for (auto *runner : m_runners) {
            runner->set(m_job.currentJob(), m_job.blob());
        }
    }
    catch (std::exception &ex) {
        printError(id(), ex.what());

        return false;
    }

    return true;
}


void xmrig::OclWorker::storeStats(uint64_t t)
{
    if (!isReady()) {
        return;
    }

    for (auto *runner : m_runners) {
        m_count += runner->processedHashes();
    }
    const uint64_t timeStamp = Chrono::steadyMSecs();

    m_hashrateData.addDataPoint(m_count, timeStamp);

    m_sharedData.setRunTime(timeStamp - t);

    GpuWorker::storeStats();
}


xmrig::IOclRunner *xmrig::OclWorker::createRunner(size_t id, const OclLaunchData &data)
{
    switch (data.algorithm.family()) {
    case Algorithm::RANDOM_X:
#       ifdef XMRIG_ALGO_RANDOMX
        if (data.thread.isAsm() && data.device.vendorId() == OCL_VENDOR_AMD) {
            return new OclRxJitRunner(id, data);
        }

        return new OclRxVmRunner(id, data);
#       else
        return nullptr;
#       endif

    case Algorithm::ARGON2:
#       ifdef XMRIG_ALGO_ARGON2
        return nullptr;
#       else
        return nullptr;
#       endif

    case Algorithm::KAWPOW:
#       ifdef XMRIG_ALGO_KAWPOW
        return new OclKawPowRunner(id, data);
#       else
        return nullptr;
#       endif

    default:
        return new OclCnRunner(id, data);
    }
}
