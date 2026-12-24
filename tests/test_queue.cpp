#include <gtest/gtest.h>

#include <cstring>
#include <thread>
#include <vector>

#include "nvme/device.h"
#include "nvme/queue.h"

namespace {

class QueueTest : public ::testing::Test {
protected:
    void SetUp() override {
        nvme_dev_cfg_default(&cfg_);
        cfg_.ns_lba_count = 64;
        cfg_.max_qid = 4;
        dev_ = nvme_dev_create(&cfg_);
        ASSERT_NE(dev_, nullptr);
        ASSERT_EQ(0, nvme_qp_init(&qp_, nvme_dev_transport(dev_), 1, kDepth));
        /* No CREATE_SQ was issued for qid 1, so the controller never consumes
         * these SQEs; the test plays the controller when posting CQEs. */
    }

    void TearDown() override {
        nvme_qp_destroy(&qp_);
        nvme_dev_destroy(dev_);
    }

    static void post_cqe(nvme_qp& qp, uint16_t index, uint16_t cid, uint8_t phase) {
        nvme_cqe* cqe = &qp.cq[index];
        cqe->cdw0 = 0;
        cqe->rsvd = 0;
        cqe->sqhd = 0;
        cqe->sqid = qp.qid;
        cqe->cid = cid;
        __atomic_store_n(&cqe->status, nvme_cqe_status_encode(phase, 0, 0, 0), __ATOMIC_RELEASE);
    }

    static nvme_sqe make_sqe(uint16_t cid) {
        nvme_sqe sqe;
        std::memset(&sqe, 0, sizeof(sqe));
        sqe.opc = NVME_IO_WRITE;
        sqe.nsid = 1;
        sqe.cid = cid;
        sqe.cdw12 = 0;
        return sqe;
    }

    nvme_dev_cfg cfg_{};
    nvme_dev_t* dev_ = nullptr;
    nvme_qp qp_{};
    static constexpr uint16_t kDepth = 8;
};

TEST_F(QueueTest, OneEntryStaysEmptyAndTheDoorbellHoldsARingIndex) {
    for (uint16_t i = 0; i < kDepth - 1; ++i) {
        nvme_sqe sqe = make_sqe(i);
        ASSERT_EQ(0, nvme_qp_submit(&qp_, &sqe, i)) << "submit " << i;
        EXPECT_EQ(i + 1u, nvme_dbl_read(nvme_dev_bar0(dev_),
                                        NVME_SQ_DBL(1, nvme_dev_doorbell_stride(dev_))));
    }
    EXPECT_TRUE(nvme_qp_full(&qp_));
    EXPECT_EQ(static_cast<uint64_t>(kDepth - 1), nvme_qp_inflight(&qp_));

    nvme_sqe overflow = make_sqe(999);
    EXPECT_EQ(NVME_QP_EAGAIN, nvme_qp_submit(&qp_, &overflow, 999));
    EXPECT_EQ(1u, nvme_qp_stalls(&qp_));

    /* The oldest in-flight SQE must not have been overwritten. */
    EXPECT_EQ(0u, qp_.sq[0].cid);
    EXPECT_EQ(1u, qp_.sq[1].cid);
}

TEST_F(QueueTest, PhaseAndOrderAcrossManyWraps) {
    /* Batches of 7 in a ring of 8, so that every batch starts at another index. */
    const uint16_t order[kDepth - 1] = {5, 2, 0, 6, 1, 4, 3};
    uint16_t cq_index = 0;
    uint8_t phase = 1;
    uint32_t total = 0;

    for (int batch = 0; batch < 24; ++batch) {
        const uint16_t first = static_cast<uint16_t>(batch * (kDepth - 1));
        for (uint16_t i = 0; i < kDepth - 1; ++i) {
            nvme_sqe sqe = make_sqe(static_cast<uint16_t>(first + i));
            ASSERT_EQ(0, nvme_qp_submit(&qp_, &sqe, sqe.cid));
            total++;
            EXPECT_EQ(total % kDepth, nvme_dbl_read(nvme_dev_bar0(dev_),
                                                    NVME_SQ_DBL(1, nvme_dev_doorbell_stride(dev_))));
        }
        for (uint16_t cid : order) {
            post_cqe(qp_, cq_index, static_cast<uint16_t>(first + cid), phase);
            cq_index = static_cast<uint16_t>((cq_index + 1) % kDepth);
            if (cq_index == 0) {
                phase ^= 1u;
            }
        }

        nvme_cqe out[16];
        ASSERT_EQ(kDepth - 1, nvme_qp_reap(&qp_, out, 16)) << "batch " << batch;
        for (uint16_t i = 0; i < kDepth - 1; ++i) {
            EXPECT_EQ(static_cast<uint16_t>(first + order[i]), out[i].cid);
        }
        EXPECT_EQ(phase, qp_.cq_phase);
        EXPECT_EQ(cq_index, qp_.cq_head);
        EXPECT_EQ(0u, nvme_qp_inflight(&qp_));
        EXPECT_FALSE(nvme_qp_full(&qp_));
    }

    /* The entries of the previous pass have the wrong phase. */
    nvme_cqe none[4];
    EXPECT_EQ(0, nvme_qp_reap(&qp_, none, 4));
    EXPECT_EQ(total, nvme_qp_completed(&qp_));
    EXPECT_EQ(total, nvme_qp_submitted(&qp_));
}

TEST_F(QueueTest, SeveralProducersPublishOnlyWrittenEntries) {
    /* This thread is the controller: whatever the doorbell covers must already be written. */
    constexpr int kProducers = 4;
    constexpr uint32_t kPerProducer = 5000;
    const uint32_t doorbell = NVME_SQ_DBL(1, nvme_dev_doorbell_stride(dev_));
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            for (uint32_t n = 0; n < kPerProducer;) {
                nvme_sqe sqe = make_sqe(static_cast<uint16_t>(p));
                sqe.cdw10 = n + 1;
                if (nvme_qp_submit(&qp_, &sqe, sqe.cid) == 0) {
                    ++n;
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    uint32_t next[kProducers] = {1, 1, 1, 1};
    uint32_t wrong = 0;
    uint32_t head = 0;
    uint8_t phase = 1;
    for (uint32_t seen = 0; seen < kProducers * kPerProducer;) {
        const uint32_t tail = nvme_dbl_read(nvme_dev_bar0(dev_), doorbell);
        if (tail == head) {
            std::this_thread::yield();
            continue;
        }
        for (; head != tail; head = (head + 1) % kDepth, ++seen) {
            const nvme_sqe sqe = qp_.sq[head];
            if (sqe.cid >= kProducers || sqe.cdw10 != next[sqe.cid]++) {
                ++wrong;
            }
            post_cqe(qp_, static_cast<uint16_t>(head), sqe.cid, phase);
            if (head == kDepth - 1) {
                phase ^= 1u;
            }
        }
        nvme_cqe out[kDepth];
        while (nvme_qp_reap(&qp_, out, kDepth) > 0) {
        }
    }
    for (auto& t : producers) {
        t.join();
    }
    EXPECT_EQ(0u, wrong);
}

} // namespace
