/*
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TCP_HARP_CUBIC_V6_H
#define TCP_HARP_CUBIC_V6_H

#include "ns3/sequence-number.h"
#include "ns3/tcp-cubic.h"

#include <cstdint>
#include <deque>
#include <set>
#include <utility>
#include <vector>

namespace ns3
{

/**
 * HARP-Cubic 6.0: conservative packet-signal detection with an adaptive gap gate.
 *
 * A packet-carried HARP signal is necessary, but it is not sufficient, for
 * protection.  Every Recovery must also have an ACK-range gap at or above a
 * robust threshold learned from confirmed non-handover Recoveries.  DATA and
 * ACK signals use the same decision and the same bounded target.
 */
class TcpHarpCubicV6 : public TcpCubic
{
  public:
    enum class HandoverDirection : uint8_t
    {
        DATA_PATH,
        ACK_PATH
    };

    static TypeId GetTypeId();

    TcpHarpCubicV6();
    TcpHarpCubicV6(const TcpHarpCubicV6& other);

    std::string GetName() const override;
    uint32_t GetSsThresh(Ptr<const TcpSocketState> tcb, uint32_t bytesInFlight) override;
    Ptr<TcpCongestionOps> Fork() override;

    void ObserveAck(const TcpHeader& tcpHeader,
                    uint32_t segmentSize,
                    uint32_t cwndSegments) override;
    bool GetRecoveryTargetUpdate(Ptr<const TcpSocketState> tcb, uint32_t& target) override;

    // Reorder-wait + undo variant (attribute ReorderWaitUndo, default off).
    // With the attribute off these overrides only forward to TcpCubic and
    // return the TcpCongestionOps default, so V6 behaves exactly as before.
    Time GetLossDetectionDelay(Ptr<const TcpSocketState> tcb) override;
    bool HoldNewDataDuringLossDefer() const override;
    void PktsAcked(Ptr<TcpSocketState> tcb, uint32_t segmentsAcked, const Time& rtt) override;
    void CongestionStateSet(Ptr<TcpSocketState> tcb,
                            const TcpSocketState::TcpCongState_t newState) override;
    void NotifyRetransmit(Ptr<const TcpSocketState> tcb,
                          SequenceNumber32 seq,
                          uint32_t size) override;

  protected:
    /** Number of retransmitted sequence numbers tracked by the current undo record (tests). */
    std::size_t GetUndoRetxTracked() const
    {
        return m_undo.retx.size();
    }

    /** Span limit (bytes above the recovery's cumulative ACK) of the retransmission tracker. */
    static constexpr int32_t kRetxSpanLimit = 1 << 30;

    /**
     * Select the beta used only for a Recovery classified as normal by V6.
     *
     * Qualified handover Recoveries, active-episode followups, and late-signal
     * updates bypass this hook so subclasses cannot override the V6 safe target.
     */
    virtual double SelectNormalLossBeta(Ptr<const TcpSocketState> tcb,
                                        uint32_t bytesInFlight);

  private:
    struct PendingGapSample
    {
        int64_t recoveryTimeNs{-1};
        int64_t confirmAfterNs{-1};
        uint32_t gapSegments{0};
    };

    struct SignalSelection
    {
        bool valid{false};
        bool merged{false};
        HandoverDirection direction{HandoverDirection::ACK_PATH};
        uint16_t epoch{0};
        int64_t timeNs{-1};
    };

    uint32_t GetNormalTarget(const TcpSocketState& tcb) const;
    uint32_t GetSnapshotTarget(double beta) const;
    uint32_t GetDynamicGapThreshold(double* median = nullptr, double* mad = nullptr) const;
    SignalSelection SelectRecentSignal(int64_t nowNs) const;
    void AddConfirmedNormalGap(uint32_t gapSegments);
    void QueuePotentialNormalGap(int64_t nowNs, uint32_t gapSegments);
    void DiscardUnconfirmedGapsForSignal(int64_t signalTimeNs);
    void ExpireTimedState(int64_t nowNs);
    void ClearPendingRecovery();
    static double Median(std::vector<double> values);

    bool m_enableAdaptiveBeta{true};
    Time m_handoverWindow{MilliSeconds(250)};
    Time m_directionMergeWindow{MilliSeconds(1)};
    double m_normalBeta{0.70};
    double m_handoverBeta{0.85};

    uint32_t m_gapThresholdFloor{7};
    uint32_t m_gapMargin{3};
    double m_gapMadMultiplier{3.0};
    uint32_t m_gapBaselineWindow{9};
    uint32_t m_gapBaselineMinSamples{3};

    uint32_t m_lastAckRangeSegments{0};
    bool m_lastAckRangeValid{false};
    int64_t m_lastAckObservationTimeNs{-1};

    bool m_lastDataSignalValid{false};
    bool m_lastAckSignalValid{false};
    uint16_t m_lastDataEpoch{0};
    uint16_t m_lastAckEpoch{0};
    int64_t m_lastDataSignalTimeNs{-1};
    int64_t m_lastAckSignalTimeNs{-1};

    bool m_activeSignalValid{false};
    // Direction/epoch identify the signal used for logging.  They do not
    // divide protection episodes: DATA and ACK share one fixed deadline and
    // one saved target.
    HandoverDirection m_activeDirection{HandoverDirection::DATA_PATH};
    uint16_t m_activeEpoch{0};
    // Retained after expiry so a mark received during the old episode cannot
    // reopen it from the opposite direction.
    int64_t m_activeUntilNs{-1};
    uint32_t m_activeTargetCwnd{0};

    std::deque<uint32_t> m_confirmedNormalGaps;
    std::deque<PendingGapSample> m_pendingGapSamples;

    bool m_pendingRecoveryValid{false};
    int64_t m_pendingRecoveryTimeNs{-1};
    int64_t m_pendingRecoveryUntilNs{-1};
    uint32_t m_pendingCwnd{0};
    uint32_t m_pendingBytesInFlight{0};
    uint32_t m_pendingNormalTarget{0};
    uint32_t m_pendingSegmentSize{0};
    uint32_t m_pendingGapSegments{0};
    uint32_t m_pendingGapThreshold{0};
    double m_pendingRatio{0.0};

    bool m_lateUpdateReady{false};
    SignalSelection m_lateSignal;

    // ---- Reorder-wait + undo variant -------------------------------------
    // Sender-side information only: HARP signals, ACK/SACK, TCP timestamps,
    // RTT samples.  Window = QueueMultiple x (SRTT - windowed min RTT),
    // clamped to [MinRttFloor, MinRttCap] x windowed min RTT.
    struct UndoState
    {
        bool active{false};        // a fast-recovery episode is being tracked
        bool applied{false};       // ssthresh was raised back to priorCwnd
        bool revoked{false};       // counter-evidence after the undo -> back to normal
        bool disabled{false};      // counter-evidence seen: no (further) undo
        uint32_t entryTsMs{0};     // TSval of the first retransmission
        SequenceNumber32 lastCumAck{0};
        uint32_t priorCwnd{0};
        uint32_t normalTarget{0};
        uint32_t evidence{0};      // cum-ACK advances echoing a TSval < entryTsMs
        uint32_t counter{0};       // cum-ACK advances echoing a TSval >= entryTsMs
        int64_t entryNs{-1};
        bool waited{false};
        // TieFix: a cum-ACK advance echoing exactly entryTsMs (1 ms tie) that
        // covers no segment retransmitted in this recovery carries no
        // information about the retransmissions -> neutral.
        uint32_t tieNeutral{0};          // tie advances ignored (no retransmission covered)
        std::set<SequenceNumber32> retx; // retransmitted, not yet cumulatively ACKed
        // Robustness: retransmission coverage is tracked only while every
        // tracked sequence number stays within kRetxSpanLimit bytes of
        // lastCumAck, so SequenceNumber32's half-range ordering is a strict
        // weak ordering on the set.  Beyond it, coverage is unknown and a tie
        // falls back to the conservative rule (counter-evidence).
        bool retxOverflow{false};
        bool hasCubicPre{false};
        CubicGrowthState cubicPre;       // CUBIC growth state before the reduction
    };

    Time GetReorderWindow(Ptr<const TcpSocketState> tcb, Time* minRtt, Time* qDelay) const;
    Time GetWindowedMinRtt() const;
    uint32_t GetSsThreshReorderVariant(Ptr<const TcpSocketState> tcb, uint32_t bytesInFlight);

    bool m_reorderWaitUndo{false};
    double m_reorderQueueMultiple{1.5};
    double m_reorderMinRttFloor{0.10};
    double m_reorderMinRttCap{0.25};
    Time m_minRttFilterWindow{Seconds(10)};

    std::deque<std::pair<int64_t, int64_t>> m_rttMinQueue; // (time ns, rtt ns), monotonic
    SequenceNumber32 m_lastCumAck{0};
    bool m_lastCumAckValid{false};
    bool m_deferActive{false};
    int64_t m_deferStartNs{-1};
    int64_t m_deferUntilNs{-1};
    UndoState m_undo;
    bool m_undoTargetPending{false};
    uint32_t m_undoTarget{0};
    bool m_tieNeedsRetx{true};    // attribute ReorderTieRequiresRetxCoverage
    bool m_undoRestoreCubic{true}; // attribute UndoRestoresCubicState
    // V6RT v2 (ReorderWaitUndo only)
    double m_deferMaxSignalAge{0.75}; // attribute ReorderDeferMaxSignalAge (x min RTT; <= 0: no limit)
    bool m_deferHoldNewData{true};    // attribute DeferSuppressesNewData
    bool m_undoNeedsSignal{true};     // attribute UndoRequiresHarpSignal
};

} // namespace ns3

#endif // TCP_HARP_CUBIC_V6_H
