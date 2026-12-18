/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Unit tests of the ReorderWaitUndo variant of TcpHarpCubicV6:
 *  - TieFix (ReorderTieRequiresRetxCoverage): a cumulative-ACK advance whose
 *    TSecr equals the 1 ms TSval of the recovery entry is counter-evidence only
 *    when it acknowledges a segment retransmitted in this recovery.
 *  - UndoRestoresCubicState: an undone recovery restores the CUBIC growth
 *    state saved before the reduction.
 *  - ReorderWaitUndo=false keeps V6 unchanged.
 *  - Robustness: the TSval test is wrap-aware (32-bit millisecond clock), the
 *    retransmission tracker stops after counter-evidence, is bounded in span
 *    and stays correctly ordered across a 32-bit sequence-number wrap.
 *  - V6RT v2: ReorderDeferMaxSignalAge (no deferral for a hole seen more than
 *    age x min RTT after the HARP signal), DeferSuppressesNewData (no new data
 *    while a deferral is pending) and UndoRequiresHarpSignal (a recovery
 *    without a deferral or a valid signal at entry is never undone).
 *    The undo-rule tests above pin UndoRequiresHarpSignal=false: their entry
 *    ACKs carry no HARP signal on purpose (v1 undo rule).
 */

#include "ns3/boolean.h"
#include "ns3/nstime.h"
#include "ns3/simulator.h"
#include "ns3/tcp-harp-cubic-v6.h"
#include "ns3/tcp-header.h"
#include "ns3/tcp-option-harp.h"
#include "ns3/tcp-option-ts.h"
#include "ns3/tcp-socket-base.h"
#include "ns3/double.h"
#include "ns3/test.h"

namespace ns3
{

namespace
{

/** Exposes the protected CUBIC growth state for the tests. */
class V6rProbe : public TcpHarpCubicV6
{
  public:
    uint32_t LastMaxCwnd() const
    {
        return SaveGrowthState().lastMaxCwnd;
    }

    Time EpochStart() const
    {
        return SaveGrowthState().epochStart;
    }

    double BicK() const
    {
        return SaveGrowthState().bicK;
    }

    uint32_t Origin() const
    {
        return SaveGrowthState().bicOriginPoint;
    }

    using TcpHarpCubicV6::GetUndoRetxTracked;

    static int32_t SpanLimit()
    {
        return kRetxSpanLimit;
    }
};

Ptr<TcpSocketState>
MakeState(uint32_t cwndSegments = 100)
{
    Ptr<TcpSocketState> tcb = CreateObject<TcpSocketState>();
    tcb->m_segmentSize = 1000;
    tcb->m_cWnd = cwndSegments * 1000;
    tcb->m_cWndInfl = tcb->m_cWnd;
    tcb->m_ssThresh = 1000000;
    tcb->m_bytesInFlight = tcb->m_cWnd;
    tcb->m_lastRtt = MilliSeconds(70);
    tcb->m_isCwndLimited = true;
    return tcb;
}

TcpHeader
TsAck(uint32_t ack, uint32_t echo, bool withSignal = false, uint16_t epoch = 3)
{
    TcpHeader h;
    h.SetFlags(TcpHeader::ACK);
    h.SetAckNumber(SequenceNumber32(ack));
    Ptr<TcpOptionTS> ts = CreateObject<TcpOptionTS>();
    ts->SetTimestamp(TcpOptionTS::NowToTsValue());
    ts->SetEcho(echo);
    h.AppendOption(ts);
    if (withSignal)
    {
        Ptr<TcpOptionHarp> harp = CreateObject<TcpOptionHarp>();
        harp->SetSignal(TcpOptionHarp::Signal::DATA_ECHO);
        harp->SetEpoch(epoch);
        h.AppendOption(harp);
    }
    return h;
}

Ptr<V6rProbe>
MakeVariant(bool tieFix, bool restore)
{
    Ptr<V6rProbe> v = CreateObject<V6rProbe>();
    v->SetAttribute("ReorderWaitUndo", BooleanValue(true));
    v->SetAttribute("ReorderTieRequiresRetxCoverage", BooleanValue(tieFix));
    v->SetAttribute("UndoRestoresCubicState", BooleanValue(restore));
    v->SetAttribute("UndoRequiresHarpSignal", BooleanValue(false));
    return v;
}

/** V6RT v2 defaults (all three v2 attributes at their default values). */
Ptr<V6rProbe>
MakeV2()
{
    Ptr<V6rProbe> v = CreateObject<V6rProbe>();
    v->SetAttribute("ReorderWaitUndo", BooleanValue(true));
    return v;
}

/** Feed one RTT sample so the windowed min RTT is minRtt; SRTT = srtt. */
void
SetRtt(Ptr<V6rProbe> v, Ptr<TcpSocketState> tcb, Time minRtt, Time srtt)
{
    tcb->m_lastRtt = minRtt;
    v->PktsAcked(tcb, 1, minRtt);
    tcb->m_srtt = srtt;
}

} // namespace

/**
 * One fast recovery entered at t = 10.0003 s (entry TSval 10000 ms) with the
 * hole at 1000 retransmitted at entry.  At +40 ms the late original fills the
 * hole (TSecr 9950 < entry): undo is applied.  At +80 ms a further advance to
 * 9000 echoes finalEcho; optionally a second hole at 6000 was retransmitted.
 */
class V6rTieTest : public TestCase
{
  public:
    V6rTieTest(std::string name,
               bool tieFix,
               bool retxSecondHole,
               uint32_t finalEcho,
               bool expectRevoke)
        : TestCase(name),
          m_tieFix(tieFix),
          m_retxSecondHole(retxSecondHole),
          m_finalEcho(finalEcho),
          m_expectRevoke(expectRevoke)
    {
    }

  private:
    void Enter()
    {
        m_v->ObserveAck(TsAck(1000, 9990), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        NS_TEST_ASSERT_MSG_EQ(m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight),
                              70000,
                              "Variant entry must use the normal CUBIC cut");
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(1000), 1000);
        if (m_retxSecondHole)
        {
            m_v->NotifyRetransmit(m_tcb, SequenceNumber32(6000), 1000);
        }
    }

    void OriginalFillsHole()
    {
        m_v->ObserveAck(TsAck(5000, 9950), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        uint32_t target = 0;
        NS_TEST_ASSERT_MSG_EQ(m_v->GetRecoveryTargetUpdate(m_tcb, target),
                              true,
                              "An older echo filling the hole must apply the undo");
        NS_TEST_ASSERT_MSG_EQ(target, 100000, "Undo must restore the pre-recovery cwnd");
    }

    void FinalAdvance()
    {
        m_v->ObserveAck(TsAck(9000, m_finalEcho),
                        m_tcb->m_segmentSize,
                        m_tcb->GetCwndInSegments());
        uint32_t target = 0;
        const bool updated = m_v->GetRecoveryTargetUpdate(m_tcb, target);
        NS_TEST_ASSERT_MSG_EQ(updated, m_expectRevoke, "Unexpected revoke decision");
        if (m_expectRevoke)
        {
            NS_TEST_ASSERT_MSG_EQ(target, 70000, "A revoke must restore the normal target");
        }
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeVariant(m_tieFix, true);
        const Time t0 = Seconds(10) + MicroSeconds(300);
        Simulator::Schedule(t0, &V6rTieTest::Enter, this);
        Simulator::Schedule(t0 + MilliSeconds(40), &V6rTieTest::OriginalFillsHole, this);
        Simulator::Schedule(t0 + MilliSeconds(80), &V6rTieTest::FinalAdvance, this);
        Simulator::Run();
        Simulator::Destroy();
    }

    bool m_tieFix;
    bool m_retxSecondHole;
    uint32_t m_finalEcho;
    bool m_expectRevoke;
    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
};

/**
 * A tie on the very first informative advance: TieFix must not count it as
 * counter-evidence when no retransmitted segment is covered, so a later older
 * echo can still apply the undo; when the advance covers the retransmission it
 * disables the undo for the whole recovery.
 */
class V6rTieFirstAdvanceTest : public TestCase
{
  public:
    V6rTieFirstAdvanceTest()
        : TestCase("V6R TieFix: tie before any retransmission is covered stays neutral")
    {
    }

  private:
    void Enter(Ptr<V6rProbe> v, Ptr<TcpSocketState> tcb)
    {
        v->ObserveAck(TsAck(1000, 9990), tcb->m_segmentSize, tcb->GetCwndInSegments());
        tcb->m_congState = TcpSocketState::CA_RECOVERY;
        v->GetSsThresh(tcb, tcb->m_bytesInFlight);
        // Only the second hole (8000) has been retransmitted so far.
        v->NotifyRetransmit(tcb, SequenceNumber32(8000), 1000);
    }

    void Tie(Ptr<V6rProbe> v, Ptr<TcpSocketState> tcb, uint32_t ack)
    {
        v->ObserveAck(TsAck(ack, 10000), tcb->m_segmentSize, tcb->GetCwndInSegments());
    }

    void Older(Ptr<V6rProbe> v, Ptr<TcpSocketState> tcb, bool expectUndo)
    {
        v->ObserveAck(TsAck(12000, 9950), tcb->m_segmentSize, tcb->GetCwndInSegments());
        uint32_t target = 0;
        NS_TEST_ASSERT_MSG_EQ(v->GetRecoveryTargetUpdate(tcb, target),
                              expectUndo,
                              "Unexpected undo after an initial tie");
    }

    void DoRun() override
    {
        const Time t0 = Seconds(10) + MicroSeconds(300);
        // Tie advance 1000 -> 3000 covers no retransmission: neutral.
        Ptr<TcpSocketState> a = MakeState();
        Ptr<V6rProbe> va = MakeVariant(true, true);
        Simulator::Schedule(t0, &V6rTieFirstAdvanceTest::Enter, this, va, a);
        Simulator::Schedule(t0 + MilliSeconds(30), &V6rTieFirstAdvanceTest::Tie, this, va, a, 3000);
        Simulator::Schedule(t0 + MilliSeconds(50), &V6rTieFirstAdvanceTest::Older, this, va, a, true);
        // Tie advance 1000 -> 9000 covers the retransmitted 8000: counter-evidence.
        Ptr<TcpSocketState> b = MakeState();
        Ptr<V6rProbe> vb = MakeVariant(true, true);
        Simulator::Schedule(t0, &V6rTieFirstAdvanceTest::Enter, this, vb, b);
        Simulator::Schedule(t0 + MilliSeconds(30), &V6rTieFirstAdvanceTest::Tie, this, vb, b, 9000);
        Simulator::Schedule(t0 + MilliSeconds(50), &V6rTieFirstAdvanceTest::Older, this, vb, b, false);
        Simulator::Run();
        Simulator::Destroy();
    }
};

/**
 * CUBIC growth state: Wmax/epoch/K/origin set by a CA epoch, changed by the
 * reduction, restored when the recovery ends undone (and only then).
 */
class V6rCubicRestoreTest : public TestCase
{
  public:
    V6rCubicRestoreTest(std::string name, bool restore, bool revoke)
        : TestCase(name),
          m_restore(restore),
          m_revoke(revoke)
    {
    }

  private:
    void FirstLoss()
    {
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        m_v->PktsAcked(m_tcb, 1, MilliSeconds(70));
        m_v->ObserveAck(TsAck(500, 4990), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight);
        m_tcb->m_congState = TcpSocketState::CA_OPEN;
        m_v->CongestionStateSet(m_tcb, TcpSocketState::CA_OPEN);
        NS_TEST_ASSERT_MSG_EQ(m_v->LastMaxCwnd(), 100, "First loss sets Wmax to cwnd");
    }

    void GrowEpoch()
    {
        m_tcb->m_cWnd = 90000;
        m_tcb->m_ssThresh = 70000;
        m_tcb->m_bytesInFlight = 90000;
        m_v->PktsAcked(m_tcb, 1, MilliSeconds(70));
        m_v->IncreaseWindow(m_tcb, 1);
        m_preLastMax = m_v->LastMaxCwnd();
        m_preEpoch = m_v->EpochStart();
        m_preK = m_v->BicK();
        m_preOrigin = m_v->Origin();
        NS_TEST_ASSERT_MSG_EQ(m_preEpoch, Seconds(6), "CA growth must start an epoch");
        NS_TEST_ASSERT_MSG_EQ((m_preK > 0.0), true, "Below Wmax the epoch has K > 0");
        NS_TEST_ASSERT_MSG_EQ(m_preOrigin, 100, "Origin is the previous Wmax");
    }

    void SpuriousRecovery()
    {
        m_v->ObserveAck(TsAck(1000, 6990), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        NS_TEST_ASSERT_MSG_EQ(m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight),
                              62000,
                              "Normal 0.7 cut of 90 segments (floor of 62.99)");
        NS_TEST_ASSERT_MSG_EQ(m_v->LastMaxCwnd(), 76, "Fast convergence: 90 x 1.7 / 2");
        NS_TEST_ASSERT_MSG_EQ(m_v->EpochStart(), Time::Min(), "Reduction ends the epoch");
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(1000), 1000);
    }

    void OriginalFillsHole()
    {
        m_v->ObserveAck(TsAck(5000, 6995), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        uint32_t target = 0;
        NS_TEST_ASSERT_MSG_EQ(m_v->GetRecoveryTargetUpdate(m_tcb, target), true, "Undo applied");
        NS_TEST_ASSERT_MSG_EQ(target, 90000, "Undo target is the prior cwnd");
        if (m_revoke)
        {
            m_v->NotifyRetransmit(m_tcb, SequenceNumber32(5500), 1000);
        }
    }

    void RetransmissionFillsHole()
    {
        m_v->ObserveAck(TsAck(6000, 7000), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        uint32_t target = 0;
        NS_TEST_ASSERT_MSG_EQ(m_v->GetRecoveryTargetUpdate(m_tcb, target), true, "Revoked");
        NS_TEST_ASSERT_MSG_EQ(target, 62000, "Revoke returns to the normal target");
    }

    void Exit()
    {
        m_tcb->m_congState = TcpSocketState::CA_OPEN;
        m_v->CongestionStateSet(m_tcb, TcpSocketState::CA_OPEN);
        const bool expectRestore = m_restore && !m_revoke;
        if (expectRestore)
        {
            NS_TEST_ASSERT_MSG_EQ(m_v->LastMaxCwnd(), m_preLastMax, "Wmax restored");
            NS_TEST_ASSERT_MSG_EQ(m_v->EpochStart(), m_preEpoch, "Epoch start restored");
            NS_TEST_ASSERT_MSG_EQ_TOL(m_v->BicK(), m_preK, 1e-12, "K restored");
            NS_TEST_ASSERT_MSG_EQ(m_v->Origin(), m_preOrigin, "Origin restored");
        }
        else
        {
            NS_TEST_ASSERT_MSG_EQ(m_v->LastMaxCwnd(), 76, "Post-reduction Wmax kept");
            NS_TEST_ASSERT_MSG_EQ(m_v->EpochStart(), Time::Min(), "Post-reduction epoch kept");
        }
    }

    void RealLossRightAfter()
    {
        // A new recovery right after: normal cut from the current cwnd and a
        // fresh undo record (the earlier retransmissions are forgotten).
        m_tcb->m_cWnd = 90000;
        m_tcb->m_bytesInFlight = 90000;
        m_v->ObserveAck(TsAck(9000, 7100), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        NS_TEST_ASSERT_MSG_EQ(m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight),
                              62000,
                              "Next recovery uses the normal cut");
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(9000), 1000);
    }

    void RealLossFilledByRetransmission()
    {
        // Retransmission (entry TSval 7200) fills the hole: counter-evidence,
        // no undo, no target update.
        m_v->ObserveAck(TsAck(15000, 7200), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        uint32_t target = 0;
        NS_TEST_ASSERT_MSG_EQ(m_v->GetRecoveryTargetUpdate(m_tcb, target),
                              false,
                              "A real loss must keep the cut");
        m_tcb->m_congState = TcpSocketState::CA_OPEN;
        m_v->CongestionStateSet(m_tcb, TcpSocketState::CA_OPEN);
        NS_TEST_ASSERT_MSG_EQ(m_v->EpochStart(), Time::Min(), "Kept cut: epoch ended");
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeVariant(true, m_restore);
        Simulator::Schedule(Seconds(5), &V6rCubicRestoreTest::FirstLoss, this);
        Simulator::Schedule(Seconds(6), &V6rCubicRestoreTest::GrowEpoch, this);
        Simulator::Schedule(Seconds(7) + MicroSeconds(300),
                            &V6rCubicRestoreTest::SpuriousRecovery,
                            this);
        Simulator::Schedule(Seconds(7) + MilliSeconds(40),
                            &V6rCubicRestoreTest::OriginalFillsHole,
                            this);
        if (m_revoke)
        {
            Simulator::Schedule(Seconds(7) + MilliSeconds(60),
                                &V6rCubicRestoreTest::RetransmissionFillsHole,
                                this);
        }
        Simulator::Schedule(Seconds(7) + MilliSeconds(80), &V6rCubicRestoreTest::Exit, this);
        Simulator::Schedule(Seconds(7) + MilliSeconds(200) + MicroSeconds(300),
                            &V6rCubicRestoreTest::RealLossRightAfter,
                            this);
        Simulator::Schedule(Seconds(7) + MilliSeconds(300),
                            &V6rCubicRestoreTest::RealLossFilledByRetransmission,
                            this);
        Simulator::Run();
        Simulator::Destroy();
    }

    bool m_restore;
    bool m_revoke;
    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
    uint32_t m_preLastMax{0};
    Time m_preEpoch;
    double m_preK{0.0};
    uint32_t m_preOrigin{0};
};

/**
 * ReorderWaitUndo=false: the new attributes and the retransmission hook must
 * not change V6 (same ssthresh, same CUBIC state, no loss-detection delay, no
 * recovery target update).
 */
class V6rDisabledUnchangedTest : public TestCase
{
  public:
    V6rDisabledUnchangedTest()
        : TestCase("V6R off: TieFix, restore and v2 attributes and the retransmit hook leave V6 "
                   "unchanged")
    {
    }

  private:
    void Step()
    {
        for (int i = 0; i < 2; ++i)
        {
            Ptr<V6rProbe> v = i == 0 ? m_a : m_b;
            Ptr<TcpSocketState> tcb = i == 0 ? m_ta : m_tb;
            v->ObserveAck(TsAck(1000, 9990, true), tcb->m_segmentSize, tcb->GetCwndInSegments());
            NS_TEST_ASSERT_MSG_EQ(v->GetLossDetectionDelay(tcb),
                                  Time(0),
                                  "V6 must never defer loss detection");
            tcb->m_congState = TcpSocketState::CA_RECOVERY;
            m_out[i] = v->GetSsThresh(tcb, tcb->m_bytesInFlight);
            v->NotifyRetransmit(tcb, SequenceNumber32(1000), 1000);
            v->ObserveAck(TsAck(5000, 9950), tcb->m_segmentSize, tcb->GetCwndInSegments());
            uint32_t target = 0;
            NS_TEST_ASSERT_MSG_EQ(v->GetRecoveryTargetUpdate(tcb, target),
                                  false,
                                  "V6 has no undo");
            tcb->m_congState = TcpSocketState::CA_OPEN;
            v->CongestionStateSet(tcb, TcpSocketState::CA_OPEN);
            m_lastMax[i] = v->LastMaxCwnd();
            m_epoch[i] = v->EpochStart();
        }
    }

    void DoRun() override
    {
        m_ta = MakeState();
        m_tb = MakeState();
        m_a = CreateObject<V6rProbe>();
        m_b = CreateObject<V6rProbe>();
        m_b->SetAttribute("ReorderTieRequiresRetxCoverage", BooleanValue(false));
        m_b->SetAttribute("UndoRestoresCubicState", BooleanValue(false));
        m_b->SetAttribute("ReorderDeferMaxSignalAge", DoubleValue(0.0));
        m_b->SetAttribute("DeferSuppressesNewData", BooleanValue(false));
        m_b->SetAttribute("UndoRequiresHarpSignal", BooleanValue(false));
        NS_TEST_ASSERT_MSG_EQ(m_a->HoldNewDataDuringLossDefer(),
                              false,
                              "V6 (variant off) must never hold new data");
        NS_TEST_ASSERT_MSG_EQ(m_b->HoldNewDataDuringLossDefer(),
                              false,
                              "V6 (variant off) must never hold new data");
        Simulator::Schedule(Seconds(10) + MicroSeconds(300), &V6rDisabledUnchangedTest::Step, this);
        Simulator::Run();
        Simulator::Destroy();
        NS_TEST_ASSERT_MSG_EQ(m_out[0], m_out[1], "Same ssthresh");
        NS_TEST_ASSERT_MSG_EQ(m_lastMax[0], m_lastMax[1], "Same Wmax");
        NS_TEST_ASSERT_MSG_EQ(m_epoch[0], m_epoch[1], "Same epoch");
        NS_TEST_ASSERT_MSG_EQ(m_ta->m_ssThresh.Get(), m_tb->m_ssThresh.Get(), "Same tcb");
    }

    Ptr<TcpSocketState> m_ta;
    Ptr<TcpSocketState> m_tb;
    Ptr<V6rProbe> m_a;
    Ptr<V6rProbe> m_b;
    uint32_t m_out[2]{0, 0};
    uint32_t m_lastMax[2]{0, 0};
    Time m_epoch[2];
};

/** Undo-target check shared by the robustness tests (inside a TestCase member). */
#define V6R_EXPECT_TARGET(v, tcb, expectUpdate, expectTarget, msg)                                 \
    do                                                                                             \
    {                                                                                              \
        uint32_t target_ = 0;                                                                      \
        const bool updated_ = (v)->GetRecoveryTargetUpdate((tcb), target_);                        \
        NS_TEST_EXPECT_MSG_EQ(updated_, (expectUpdate), msg);                                      \
        if (updated_ && (expectUpdate))                                                            \
        {                                                                                          \
            NS_TEST_EXPECT_MSG_EQ(target_, (expectTarget), msg);                                   \
        }                                                                                          \
    } while (false)

/**
 * 32-bit TSval wraparound (the TSval is simulation milliseconds modulo 2^32,
 * so it wraps after ~49.7 days).  The recovery is entered entryMs after
 * 2^32 ms (negative: before the wrap).  At +40 ms the late original fills the
 * hole echoing olderEcho (sent before the entry, possibly on the other side of
 * the wrap): the undo must be applied.  At +80 ms an advance to 9000 echoes
 * finalEcho: revoke expected iff it is newer than the entry TSval.
 */
class V6rTsWrapTest : public TestCase
{
  public:
    V6rTsWrapTest(std::string name, int64_t entryMs, uint32_t olderEcho, uint32_t finalEcho,
                  bool expectRevoke)
        : TestCase(name),
          m_entryMs(entryMs),
          m_olderEcho(olderEcho),
          m_finalEcho(finalEcho),
          m_expectRevoke(expectRevoke)
    {
    }

  private:
    void Enter()
    {
        m_v->ObserveAck(TsAck(1000, m_olderEcho), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight);
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(1000), 1000);
    }

    void OriginalFillsHole()
    {
        m_v->ObserveAck(TsAck(5000, m_olderEcho), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        V6R_EXPECT_TARGET(m_v, m_tcb, true, 100000u, "An echo older than entry across the wrap undoes");
    }

    void FinalAdvance()
    {
        m_v->ObserveAck(TsAck(9000, m_finalEcho), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        V6R_EXPECT_TARGET(m_v, m_tcb, m_expectRevoke, 70000u, "Unexpected revoke decision across the wrap");
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeVariant(true, true);
        const int64_t wrapMs = int64_t{1} << 32;
        const Time t0 = MilliSeconds(wrapMs + m_entryMs) + MicroSeconds(300);
        Simulator::Schedule(t0, &V6rTsWrapTest::Enter, this);
        Simulator::Schedule(t0 + MilliSeconds(40), &V6rTsWrapTest::OriginalFillsHole, this);
        Simulator::Schedule(t0 + MilliSeconds(80), &V6rTsWrapTest::FinalAdvance, this);
        Simulator::Run();
        Simulator::Destroy();
    }

    int64_t m_entryMs;
    uint32_t m_olderEcho;
    uint32_t m_finalEcho;
    bool m_expectRevoke;
    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
};

/**
 * After counter-evidence the recovery is disabled: the retransmission tracker
 * is emptied and later retransmissions are no longer inserted; no undo follows.
 */
class V6rStopTrackingTest : public TestCase
{
  public:
    V6rStopTrackingTest()
        : TestCase("V6R robustness: counter-evidence stops retransmission tracking")
    {
    }

  private:
    void Enter()
    {
        m_v->ObserveAck(TsAck(1000, 9990), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight);
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(1000), 1000);
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(6000), 1000);
        NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 2u, "Both retransmissions tracked");
    }

    void Counter()
    {
        // Covers the retransmitted 1000 with an echo newer than the entry.
        m_v->ObserveAck(TsAck(2000, 10001), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 0u, "Tracker emptied by counter-evidence");
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(7000), 1000);
        NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 0u, "No insertion after counter-evidence");
    }

    void Older()
    {
        m_v->ObserveAck(TsAck(8000, 9950), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        V6R_EXPECT_TARGET(m_v, m_tcb, false, 0u, "A disabled recovery is never undone");
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeVariant(true, true);
        const Time t0 = Seconds(10) + MicroSeconds(300);
        Simulator::Schedule(t0, &V6rStopTrackingTest::Enter, this);
        Simulator::Schedule(t0 + MilliSeconds(30), &V6rStopTrackingTest::Counter, this);
        Simulator::Schedule(t0 + MilliSeconds(50), &V6rStopTrackingTest::Older, this);
        Simulator::Run();
        Simulator::Destroy();
    }

    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
};

/**
 * Span guard: a retransmission kRetxSpanLimit or more bytes beyond the
 * recovery's cumulative ACK stops coverage tracking; a later tie then falls
 * back to the conservative rule (counter-evidence -> revoke).  Without the far
 * retransmission the same tie stays neutral.
 */
class V6rSpanGuardTest : public TestCase
{
  public:
    V6rSpanGuardTest(std::string name, bool farRetx)
        : TestCase(name),
          m_farRetx(farRetx)
    {
    }

  private:
    void Enter()
    {
        m_v->ObserveAck(TsAck(1000, 9990), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight);
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(1000), 1000);
        // Just inside the limit: tracked.
        m_v->NotifyRetransmit(m_tcb,
                              SequenceNumber32(1000 + static_cast<uint32_t>(V6rProbe::SpanLimit()) - 1),
                              1000);
        NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 2u, "Retransmissions inside the span tracked");
    }

    void OriginalFillsHole()
    {
        m_v->ObserveAck(TsAck(5000, 9950), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        V6R_EXPECT_TARGET(m_v, m_tcb, true, 100000u, "Older echo applies the undo");
        if (m_farRetx)
        {
            m_v->NotifyRetransmit(m_tcb,
                                  SequenceNumber32(5000 + static_cast<uint32_t>(V6rProbe::SpanLimit())),
                                  1000);
            NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 0u, "Span overflow stops tracking");
            m_v->NotifyRetransmit(m_tcb, SequenceNumber32(6000), 1000);
            NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 0u, "No insertion after overflow");
        }
    }

    void Tie()
    {
        // Tie (echo == entry TSval 10000) over 5000..9000: no tracked
        // retransmission is covered (the in-span one is far above).
        m_v->ObserveAck(TsAck(9000, 10000), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        V6R_EXPECT_TARGET(m_v,
                          m_tcb,
                          m_farRetx,
                          70000u,
                          (m_farRetx ? "After overflow a tie is counter-evidence"
                                     : "Without overflow the tie stays neutral"));
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeVariant(true, true);
        const Time t0 = Seconds(10) + MicroSeconds(300);
        Simulator::Schedule(t0, &V6rSpanGuardTest::Enter, this);
        Simulator::Schedule(t0 + MilliSeconds(40), &V6rSpanGuardTest::OriginalFillsHole, this);
        Simulator::Schedule(t0 + MilliSeconds(80), &V6rSpanGuardTest::Tie, this);
        Simulator::Run();
        Simulator::Destroy();
    }

    bool m_farRetx;
    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
};

/**
 * Retransmission tracking across a 32-bit sequence-number wrap: holes at
 * 2^32 - 1000 and 1000 (after the wrap).  A cumulative ACK to 200 covers only
 * the first; a tie advance to 2000 then covers the second (counter-evidence).
 */
class V6rSeqWrapTrackingTest : public TestCase
{
  public:
    V6rSeqWrapTrackingTest()
        : TestCase("V6R robustness: retransmission tracking across a sequence wrap")
    {
    }

  private:
    void Enter()
    {
        m_v->ObserveAck(TsAck(kPreWrap, 9990), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight);
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(kPreWrap), 1000);
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(1000), 1000);
        NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 2u, "Both sides of the wrap tracked");
    }

    void OriginalFillsFirstHole()
    {
        m_v->ObserveAck(TsAck(200, 9950), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        NS_TEST_EXPECT_MSG_EQ(m_v->GetUndoRetxTracked(), 1u, "Only the pre-wrap hole is covered");
        V6R_EXPECT_TARGET(m_v, m_tcb, true, 100000u, "Older echo applies the undo");
    }

    void TieCoversSecondHole()
    {
        m_v->ObserveAck(TsAck(2000, 10000), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        V6R_EXPECT_TARGET(m_v, m_tcb, true, 70000u, "A tie covering the post-wrap retransmission revokes");
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeVariant(true, true);
        const Time t0 = Seconds(10) + MicroSeconds(300);
        Simulator::Schedule(t0, &V6rSeqWrapTrackingTest::Enter, this);
        Simulator::Schedule(t0 + MilliSeconds(40), &V6rSeqWrapTrackingTest::OriginalFillsFirstHole, this);
        Simulator::Schedule(t0 + MilliSeconds(80), &V6rSeqWrapTrackingTest::TieCoversSecondHole, this);
        Simulator::Run();
        Simulator::Destroy();
    }

    static constexpr uint32_t kPreWrap = 4294966296U; // 2^32 - 1000
    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
};

/**
 * v2 ReorderDeferMaxSignalAge.  Min RTT 70 ms, SRTT 90 ms: reorder window
 * clamp(1.5 x 20, 7, 17.5) = 17.5 ms.  HARP signal at t0; loss detection is
 * asked for at t0 + askMs.  With maxAge = 0.75 the limit is 52.5 ms.
 */
class V6rSignalAgeTest : public TestCase
{
  public:
    V6rSignalAgeTest(std::string name, double maxAge, int64_t askMs, bool expectDefer)
        : TestCase(name),
          m_maxAge(maxAge),
          m_askMs(askMs),
          m_expectDefer(expectDefer)
    {
    }

  private:
    void Rtt()
    {
        SetRtt(m_v, m_tcb, MilliSeconds(70), MilliSeconds(90));
    }

    void Signal()
    {
        m_v->ObserveAck(TsAck(1000, 9990, true), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
    }

    void Ask()
    {
        const Time d = m_v->GetLossDetectionDelay(m_tcb);
        NS_TEST_ASSERT_MSG_EQ(d,
                              m_expectDefer ? MicroSeconds(17500) : Time(0),
                              "Unexpected loss-detection deferral for this signal age");
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeV2();
        m_v->SetAttribute("ReorderDeferMaxSignalAge", DoubleValue(m_maxAge));
        const Time t0 = Seconds(10);
        Simulator::Schedule(t0 - MilliSeconds(100), &V6rSignalAgeTest::Rtt, this);
        Simulator::Schedule(t0, &V6rSignalAgeTest::Signal, this);
        Simulator::Schedule(t0 + MilliSeconds(m_askMs), &V6rSignalAgeTest::Ask, this);
        Simulator::Run();
        Simulator::Destroy();
    }

    double m_maxAge;
    int64_t m_askMs;
    bool m_expectDefer;
    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
};

/**
 * v2 DeferSuppressesNewData: the congestion-control hook and the socket's
 * available-window rule (TcpSocketBase::ComputeAvailableWindow) during a
 * pending loss-detection deferral.  Window 100000 B, 60000 B in flight,
 * 5000 B marked lost.
 */
class V6rHoldNewDataTest : public TestCase
{
  public:
    V6rHoldNewDataTest()
        : TestCase("V6RT v2: DeferSuppressesNewData holds new data only during a deferral")
    {
    }

  private:
    void DoRun() override
    {
        Ptr<V6rProbe> on = MakeV2();
        Ptr<V6rProbe> off = MakeV2();
        off->SetAttribute("DeferSuppressesNewData", BooleanValue(false));
        Ptr<V6rProbe> v6 = CreateObject<V6rProbe>(); // ReorderWaitUndo=false
        NS_TEST_ASSERT_MSG_EQ(on->HoldNewDataDuringLossDefer(), true, "v2 default holds");
        NS_TEST_ASSERT_MSG_EQ(off->HoldNewDataDuringLossDefer(), false, "attribute off");
        NS_TEST_ASSERT_MSG_EQ(v6->HoldNewDataDuringLossDefer(), false, "V6 never holds");

        const uint32_t win = 100000;
        const uint32_t inflight = 60000;
        const uint32_t lost = 5000;
        auto avail = [&](bool pending, Ptr<V6rProbe> cc) {
            return TcpSocketBase::ComputeAvailableWindow(win,
                                                         inflight,
                                                         pending ? lost : 0,
                                                         pending,
                                                         pending && cc->HoldNewDataDuringLossDefer());
        };
        // No deferral pending: identical for every configuration.
        NS_TEST_ASSERT_MSG_EQ(avail(false, on), 40000, "no deferral: window - inflight");
        NS_TEST_ASSERT_MSG_EQ(avail(false, off), 40000, "no deferral: window - inflight");
        NS_TEST_ASSERT_MSG_EQ(avail(false, v6), 40000, "no deferral: window - inflight");
        // Deferral pending: v2 sends nothing; v1 keeps lost segments in flight.
        NS_TEST_ASSERT_MSG_EQ(avail(true, on), 0, "v2: no new data during a deferral");
        NS_TEST_ASSERT_MSG_EQ(avail(true, off), 35000, "v1: lost segments stay in flight");
        // Plain rule edge cases.
        NS_TEST_ASSERT_MSG_EQ(TcpSocketBase::ComputeAvailableWindow(win, 98000, 5000, true, false),
                              0,
                              "inflight + lost above the window");
        NS_TEST_ASSERT_MSG_EQ(TcpSocketBase::ComputeAvailableWindow(win, 120000, 0, false, false),
                              0,
                              "inflight above the window");
    }
};

/**
 * v2 UndoRequiresHarpSignal.  Fast recovery entered at t0 = 10.0003 s (entry
 * TSval 10000) with the hole at 1000 retransmitted at entry; at +40 ms the
 * late original fills the hole (TSecr 9950 < entry): the undo applies only if
 * the recovery is tracked.
 *   mode NONE:   no HARP signal at all
 *   mode SIGNAL: a HARP signal 20 ms before entry (valid at entry)
 *   mode WAITED: min RTT 300 ms, signal at t0 - 260 ms, deferral asked at
 *                t0 - 50 ms (age 210 ms <= 225 ms); at entry the signal is
 *                older than the 250 ms handover window, so only "waited" holds
 */
class V6rUndoSignalTest : public TestCase
{
  public:
    enum class Mode
    {
        NONE,
        SIGNAL,
        WAITED
    };

    V6rUndoSignalTest(std::string name, bool requireSignal, Mode mode, bool expectUndo)
        : TestCase(name),
          m_requireSignal(requireSignal),
          m_mode(mode),
          m_expectUndo(expectUndo)
    {
    }

  private:
    void Rtt()
    {
        SetRtt(m_v, m_tcb, MilliSeconds(300), MilliSeconds(330));
    }

    void Ack(bool withSignal)
    {
        m_v->ObserveAck(TsAck(1000, 9700, withSignal),
                        m_tcb->m_segmentSize,
                        m_tcb->GetCwndInSegments());
    }

    void Defer()
    {
        NS_TEST_ASSERT_MSG_GT(m_v->GetLossDetectionDelay(m_tcb),
                              Time(0),
                              "The deferral must be granted (signal age 210 ms <= 225 ms)");
    }

    void Enter()
    {
        m_tcb->m_congState = TcpSocketState::CA_RECOVERY;
        m_v->GetSsThresh(m_tcb, m_tcb->m_bytesInFlight);
        m_v->NotifyRetransmit(m_tcb, SequenceNumber32(1000), 1000);
        NS_TEST_ASSERT_MSG_EQ(m_v->GetUndoRetxTracked(),
                              m_expectUndo ? 1U : 0U,
                              "Retransmissions are tracked only for an undo candidate");
    }

    void Fill()
    {
        m_v->ObserveAck(TsAck(5000, 9950), m_tcb->m_segmentSize, m_tcb->GetCwndInSegments());
        uint32_t target = 0;
        const bool updated = m_v->GetRecoveryTargetUpdate(m_tcb, target);
        NS_TEST_ASSERT_MSG_EQ(updated, m_expectUndo, "Unexpected undo decision");
        if (m_expectUndo)
        {
            NS_TEST_ASSERT_MSG_EQ(target, 100000, "Undo must restore the pre-recovery cwnd");
        }
    }

    void DoRun() override
    {
        m_tcb = MakeState();
        m_v = MakeV2();
        m_v->SetAttribute("UndoRequiresHarpSignal", BooleanValue(m_requireSignal));
        const Time t0 = Seconds(10) + MicroSeconds(300);
        if (m_mode == Mode::NONE)
        {
            Simulator::Schedule(t0 - MilliSeconds(20), &V6rUndoSignalTest::Ack, this, false);
        }
        else if (m_mode == Mode::SIGNAL)
        {
            Simulator::Schedule(t0 - MilliSeconds(20), &V6rUndoSignalTest::Ack, this, true);
        }
        else
        {
            Simulator::Schedule(t0 - MilliSeconds(400), &V6rUndoSignalTest::Rtt, this);
            Simulator::Schedule(t0 - MilliSeconds(260), &V6rUndoSignalTest::Ack, this, true);
            Simulator::Schedule(t0 - MilliSeconds(50), &V6rUndoSignalTest::Defer, this);
        }
        Simulator::Schedule(t0, &V6rUndoSignalTest::Enter, this);
        Simulator::Schedule(t0 + MilliSeconds(40), &V6rUndoSignalTest::Fill, this);
        Simulator::Run();
        Simulator::Destroy();
    }

    bool m_requireSignal;
    Mode m_mode;
    bool m_expectUndo;
    Ptr<TcpSocketState> m_tcb;
    Ptr<V6rProbe> m_v;
};

class TcpHarpCubicV6rTestSuite : public TestSuite
{
  public:
    TcpHarpCubicV6rTestSuite()
        : TestSuite("tcp-harp-cubic-v6r", Type::UNIT)
    {
        AddTestCase(new V6rTieTest("V6R TieFix: tie over never-retransmitted data keeps the undo",
                                   true,
                                   false,
                                   10000,
                                   false),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rTieTest("V6R original rule: the same tie revokes the undo",
                                   false,
                                   false,
                                   10000,
                                   true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rTieTest("V6R TieFix: tie covering a retransmission revokes the undo",
                                   true,
                                   true,
                                   10000,
                                   true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rTieTest("V6R TieFix: echo newer than entry stays counter-evidence",
                                   true,
                                   false,
                                   10001,
                                   true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rTieFirstAdvanceTest(), TestCase::Duration::QUICK);
        AddTestCase(new V6rCubicRestoreTest("V6R undo restores the CUBIC growth state", true, false),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rCubicRestoreTest("V6R restore off keeps the post-cut CUBIC state",
                                            false,
                                            false),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rCubicRestoreTest("V6R revoked undo does not restore CUBIC state",
                                            true,
                                            true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rDisabledUnchangedTest(), TestCase::Duration::QUICK);
        AddTestCase(new V6rTsWrapTest("V6R robustness: TSval wrap, entry before the wrap, newer "
                                      "post-wrap echo revokes",
                                      -5,
                                      0xFFFFFFF0U,
                                      2,
                                      true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rTsWrapTest("V6R robustness: TSval wrap, entry after the wrap, older "
                                      "pre-wrap echo undoes and a tie stays neutral",
                                      3,
                                      0xFFFFFFFEU,
                                      3,
                                      false),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rTsWrapTest("V6R robustness: TSval wrap, entry exactly at the wrap "
                                      "(TSval 0), echo 1 revokes",
                                      0,
                                      0xFFFFFFFFU,
                                      1,
                                      true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rStopTrackingTest(), TestCase::Duration::QUICK);
        AddTestCase(new V6rSpanGuardTest("V6R robustness: span overflow makes a tie "
                                         "counter-evidence",
                                         true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rSpanGuardTest("V6R robustness: in-span tracking keeps the tie neutral",
                                         false),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rSeqWrapTrackingTest(), TestCase::Duration::QUICK);
        AddTestCase(new V6rSignalAgeTest("V6RT v2: hole 50 ms after the signal (<= 0.75 x 70 ms) "
                                         "is deferred",
                                         0.75,
                                         50,
                                         true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rSignalAgeTest("V6RT v2: hole 55 ms after the signal (> 0.75 x 70 ms) "
                                         "is not deferred",
                                         0.75,
                                         55,
                                         false),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rSignalAgeTest("V6RT v2: hole at the signal time is deferred",
                                         0.75,
                                         0,
                                         true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rSignalAgeTest("V6RT v2: ReorderDeferMaxSignalAge <= 0 removes the "
                                         "limit (v1)",
                                         0.0,
                                         200,
                                         true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rHoldNewDataTest(), TestCase::Duration::QUICK);
        AddTestCase(new V6rUndoSignalTest("V6RT v2: recovery without HARP signal is not undone",
                                          true,
                                          V6rUndoSignalTest::Mode::NONE,
                                          false),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rUndoSignalTest("V6RT v2: recovery with a valid HARP signal is undone",
                                          true,
                                          V6rUndoSignalTest::Mode::SIGNAL,
                                          true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rUndoSignalTest("V6RT v2: recovery after a deferral is undone even "
                                          "when the signal has expired",
                                          true,
                                          V6rUndoSignalTest::Mode::WAITED,
                                          true),
                    TestCase::Duration::QUICK);
        AddTestCase(new V6rUndoSignalTest("V6RT v2: UndoRequiresHarpSignal=false undoes a "
                                          "recovery without signal (v1)",
                                          false,
                                          V6rUndoSignalTest::Mode::NONE,
                                          true),
                    TestCase::Duration::QUICK);
    }
};

static TcpHarpCubicV6rTestSuite g_tcpHarpCubicV6rTestSuite;

} // namespace ns3
