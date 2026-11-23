/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "tcp-harp-cubic-v7.h"

#include "tcp-hybrid-cubic.h"

#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/log.h"
#include "ns3/node-list.h"
#include "ns3/object-vector.h"
#include "ns3/packet.h"
#include "ns3/pointer.h"
#include "ns3/simulator.h"
#include "ns3/tcp-header.h"
#include "ns3/tcp-l4-protocol.h"
#include "ns3/tcp-option-harp.h"
#include "ns3/tcp-socket-base.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("TcpHarpCubicV7");
NS_OBJECT_ENSURE_REGISTERED(TcpHarpCubicV7);

TypeId
TcpHarpCubicV7::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::TcpHarpCubicV7")
            .SetParent<TcpHarpCubicV6>()
            .SetGroupName("Internet")
            .AddConstructor<TcpHarpCubicV7>()
            .AddAttribute("MonitorInterval",
                          "Sender feature-sampling interval for the v2-A model",
                          TimeValue(MilliSeconds(100)),
                          MakeTimeAccessor(&TcpHarpCubicV7::m_monitorInterval),
                          MakeTimeChecker())
            .AddAttribute("WarmupIntervals",
                          "Valid delivery-rate intervals required before ML assistance",
                          UintegerValue(5),
                          MakeUintegerAccessor(&TcpHarpCubicV7::m_warmupIntervals),
                          MakeUintegerChecker<uint32_t>(1))
            .AddAttribute("AssistEnabled",
                          "Allow a ready v2-A prediction to alter V6 normal-loss beta",
                          BooleanValue(true),
                          MakeBooleanAccessor(&TcpHarpCubicV7::m_assistEnabled),
                          MakeBooleanChecker())
            .AddAttribute("RandomThreshold",
                          "Maximum congestion probability that permits random-loss assistance",
                          DoubleValue(0.00025),
                          MakeDoubleAccessor(&TcpHarpCubicV7::m_randomThreshold),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("RandomBeta",
                          "Normal-loss beta selected for a high-confidence random loss",
                          DoubleValue(0.95),
                          MakeDoubleAccessor(&TcpHarpCubicV7::m_randomBeta),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("V2BandwidthWindow",
                          "Sender delivery-rate history used by the v2-A estimator",
                          TimeValue(Seconds(5)),
                          MakeTimeAccessor(&TcpHarpCubicV7::m_bandwidthWindow),
                          MakeTimeChecker())
            .AddAttribute("V2BandwidthQuantile",
                          "High delivery-rate quantile used as the v2-A bandwidth estimate",
                          DoubleValue(0.90),
                          MakeDoubleAccessor(&TcpHarpCubicV7::m_bandwidthQuantile),
                          MakeDoubleChecker<double>(0.5, 1.0))
            .AddAttribute("ExcludeHarpRecoveriesFromLossHistory",
                          "(A) Count only V6-normal Recoveries in the v2-A loss_history "
                          "feature; HARP-owned Recoveries, including late-signal "
                          "revisions, are excluded",
                          BooleanValue(false),
                          MakeBooleanAccessor(
                              &TcpHarpCubicV7::m_excludeHarpRecoveriesFromLossHistory),
                          MakeBooleanChecker())
            .AddAttribute("ResetEstimatorOnHarpSignal",
                          "(B) On each new HARP DATA/ACK signal epoch, clear the min-RTT "
                          "and delivery-rate history, discard the interval that spans the "
                          "path change, and require a fresh v2-A warmup",
                          BooleanValue(false),
                          MakeBooleanAccessor(&TcpHarpCubicV7::m_resetEstimatorOnHarpSignal),
                          MakeBooleanChecker())
            .AddTraceSource("CongestionProbability",
                            "v2-A probability that a V6-normal loss is congestion-driven",
                            MakeTraceSourceAccessor(&TcpHarpCubicV7::m_congestionProbability),
                            "ns3::TracedValueCallback::Double")
            .AddTraceSource("SelectedNormalBeta",
                            "Beta selected for the current V6-normal loss",
                            MakeTraceSourceAccessor(&TcpHarpCubicV7::m_selectedNormalBeta),
                            "ns3::TracedValueCallback::Double")
            .AddTraceSource("RandomAssist",
                            "One when ML assistance changed a V6-normal loss response",
                            MakeTraceSourceAccessor(&TcpHarpCubicV7::m_randomAssist),
                            "ns3::TracedValueCallback::Uint32");
    return tid;
}

TcpHarpCubicV7::TcpHarpCubicV7()
    : TcpHarpCubicV6()
{
}

TcpHarpCubicV7::TcpHarpCubicV7(const TcpHarpCubicV7& other)
    : TcpHarpCubicV6(other),
      m_monitorInterval(other.m_monitorInterval),
      m_warmupIntervals(other.m_warmupIntervals),
      m_assistEnabled(other.m_assistEnabled),
      m_randomThreshold(other.m_randomThreshold),
      m_randomBeta(other.m_randomBeta),
      m_bandwidthWindow(other.m_bandwidthWindow),
      m_bandwidthQuantile(other.m_bandwidthQuantile),
      m_excludeHarpRecoveriesFromLossHistory(other.m_excludeHarpRecoveriesFromLossHistory),
      m_resetEstimatorOnHarpSignal(other.m_resetEstimatorOnHarpSignal)
{
}

TcpHarpCubicV7::~TcpHarpCubicV7()
{
    if (m_sampleEvent.IsPending())
    {
        m_sampleEvent.Cancel();
    }
}

std::string
TcpHarpCubicV7::GetName() const
{
    return "TcpHarpCubicV7";
}

void
TcpHarpCubicV7::Init(Ptr<TcpSocketState> tcb)
{
    m_tcb = tcb;
    TcpHarpCubicV6::Init(tcb);
}

void
TcpHarpCubicV7::PktsAcked(Ptr<TcpSocketState> tcb,
                          uint32_t segmentsAcked,
                          const Time& rtt)
{
    TcpHarpCubicV6::PktsAcked(tcb, segmentsAcked, rtt);
    EnsureStarted(tcb);
    RecordIntervalTraffic(0,
                          static_cast<uint64_t>(segmentsAcked) * tcb->m_segmentSize,
                          rtt.IsStrictlyPositive() ? rtt.GetSeconds() : 0.0);
}

void
TcpHarpCubicV7::RecordIntervalTraffic(uint64_t sentBytes,
                                      uint64_t ackedBytes,
                                      double rttSeconds)
{
    m_bytesSent += sentBytes;
    m_bytesAcked += ackedBytes;
    if (rttSeconds > 0.0)
    {
        m_rttSamples.push_back(rttSeconds);
    }
}

uint32_t
TcpHarpCubicV7::GetSsThresh(Ptr<const TcpSocketState> tcb, uint32_t bytesInFlight)
{
    // Qualified HARP paths bypass SelectNormalLossBeta(), so reset the ML-only
    // traces before the V6 policy determines which branch owns this Recovery.
    m_congestionProbability = 1.0;
    m_selectedNormalBeta = 0.0;
    m_randomAssist = 0;
    m_normalPathTaken = false;

    const uint32_t target = TcpHarpCubicV6::GetSsThresh(tcb, bytesInFlight);

    // (A) A HARP-owned Recovery (qualified signal or active episode) bypasses
    // SelectNormalLossBeta().  Counting it would raise loss_history after every
    // handover, which pushes v2-A towards "random" for the next real loss.
    const bool countLoss = !m_excludeHarpRecoveriesFromLossHistory || m_normalPathTaken;
    if (countLoss)
    {
        ++m_senderLossEvents;
    }
    // Only a counted normal Recovery can later be revised by a late HARP signal.
    m_retractableLossValid = m_excludeHarpRecoveriesFromLossHistory && m_normalPathTaken;
    m_retractableLossFolded = false;
    m_retractableLossContribution = 0.0;
    NS_LOG_INFO("HarpV7LossHistory"
                << " event=RECOVERY"
                << " normal_path=" << (m_normalPathTaken ? 1 : 0)
                << " counted=" << (countLoss ? 1 : 0));
    return target;
}

bool
TcpHarpCubicV7::GetRecoveryTargetUpdate(Ptr<const TcpSocketState> tcb, uint32_t& target)
{
    const bool updated = TcpHarpCubicV6::GetRecoveryTargetUpdate(tcb, target);
    if (updated && m_retractableLossValid)
    {
        // V6 re-owned a Recovery that was first counted as normal loss.
        if (!m_retractableLossFolded)
        {
            if (m_senderLossEvents > 0)
            {
                --m_senderLossEvents;
            }
        }
        else
        {
            m_lossHistory = std::max(0.0, m_lossHistory - m_retractableLossContribution);
        }
        ++m_retractedLossEvents;
        NS_LOG_INFO("HarpV7LossHistory"
                    << " event=LATE_SIGNAL_RETRACT"
                    << " already_folded=" << (m_retractableLossFolded ? 1 : 0)
                    << " retracted_contribution=" << m_retractableLossContribution
                    << " loss_history=" << m_lossHistory);
    }
    if (updated)
    {
        m_retractableLossValid = false;
    }
    return updated;
}

void
TcpHarpCubicV7::ObserveAck(const TcpHeader& tcpHeader,
                           uint32_t segmentSize,
                           uint32_t cwndSegments)
{
    TcpHarpCubicV6::ObserveAck(tcpHeader, segmentSize, cwndSegments);

    for (const auto& option : tcpHeader.GetOptionList())
    {
        if (option->GetKind() != TcpOption::HARP)
        {
            continue;
        }
        const auto harp = DynamicCast<const TcpOptionHarp>(option);
        if (!harp)
        {
            continue;
        }

        if (harp->GetSignal() == TcpOptionHarp::Signal::DATA_ECHO)
        {
            const bool newEpoch = !m_seenDataEpochValid || harp->GetEpoch() != m_seenDataEpoch;
            m_seenDataEpochValid = true;
            m_seenDataEpoch = harp->GetEpoch();
            if (newEpoch && m_resetEstimatorOnHarpSignal)
            {
                ResetPathEstimator("DATA", harp->GetEpoch());
            }
        }
        else if (harp->GetSignal() == TcpOptionHarp::Signal::ACK_MARK)
        {
            const bool newEpoch = !m_seenAckEpochValid || harp->GetEpoch() != m_seenAckEpoch;
            m_seenAckEpochValid = true;
            m_seenAckEpoch = harp->GetEpoch();
            if (newEpoch && m_resetEstimatorOnHarpSignal)
            {
                ResetPathEstimator("ACK", harp->GetEpoch());
            }
        }
    }
}

void
TcpHarpCubicV7::ResetPathEstimator(const char* direction, uint16_t epoch)
{
    // (B) A handover changes the propagation RTT and possibly the bottleneck.
    // Lifetime min-RTT and the 5 s delivery-rate quantile then describe the old
    // path; keeping them biases latency_ratio, cwnd_bdp_ratio and
    // normalized_throughput.  Until a fresh warmup completes, the prediction is
    // not ready and V7 falls back to the V6 normal beta.
    // loss_history is not path-specific and is retained.
    m_deliveryRateHistory.clear();
    m_estimatedBandwidthPps = 0.0;
    m_estimatedBdpPackets = 0.0;
    m_minRttSeconds = 0.0;
    m_minAverageRtt = 0.0;
    m_latestV2FeatureValid = false;
    m_intervalCrossesPathChange = true;
    ++m_pathEstimatorResets;
    NS_LOG_INFO("HarpV7Estimator"
                << " event=PATH_RESET"
                << " direction=" << direction
                << " epoch=" << epoch
                << " resets=" << m_pathEstimatorResets);
}

Ptr<TcpCongestionOps>
TcpHarpCubicV7::Fork()
{
    return CopyObject<TcpHarpCubicV7>(this);
}

uint64_t
TcpHarpCubicV7::GetMlLossDecisions() const
{
    return m_mlLossDecisions;
}

uint64_t
TcpHarpCubicV7::GetMlRandomAssists() const
{
    return m_mlRandomAssists;
}

uint64_t
TcpHarpCubicV7::GetPathEstimatorResets() const
{
    return m_pathEstimatorResets;
}

uint64_t
TcpHarpCubicV7::GetRetractedLossEvents() const
{
    return m_retractedLossEvents;
}

uint32_t
TcpHarpCubicV7::GetPendingSenderLossEvents() const
{
    return m_senderLossEvents;
}

double
TcpHarpCubicV7::GetLossHistory() const
{
    return m_lossHistory;
}

std::size_t
TcpHarpCubicV7::GetDeliveryRateHistorySize() const
{
    return m_deliveryRateHistory.size();
}

double
TcpHarpCubicV7::GetMinRttSeconds() const
{
    return m_minRttSeconds;
}

bool
TcpHarpCubicV7::IsV2FeatureValid() const
{
    return m_latestV2FeatureValid;
}

double
TcpHarpCubicV7::SelectNormalLossBeta(Ptr<const TcpSocketState> tcb,
                                     uint32_t bytesInFlight)
{
    m_normalPathTaken = true;
    const double fallback =
        TcpHarpCubicV6::SelectNormalLossBeta(tcb, bytesInFlight);
    double probability = 1.0;
    double selected = fallback;
    uint32_t assisted = 0;
    const bool controlReady = GetCongestionPrediction(probability);

    if (controlReady)
    {
        probability = std::clamp(probability, 0.0, 1.0);
        m_congestionProbability = probability;
        if (m_assistEnabled && probability <= m_randomThreshold)
        {
            // Random-loss assistance is deliberately conservative: even a
            // misconfigured RandomBeta must never reduce the V6 normal-loss
            // target more aggressively than the inherited policy.
            selected = std::max(fallback, m_randomBeta);
            assisted = selected > fallback ? 1 : 0;
        }
    }

    m_selectedNormalBeta = selected;
    m_randomAssist = assisted;
    ++m_mlLossDecisions;
    m_mlRandomAssists += assisted;

    NS_LOG_INFO("HarpV7MlDecision"
                << " control_ready=" << (controlReady ? 1 : 0)
                << " congestion_probability=" << probability
                << " threshold=" << m_randomThreshold
                << " assisted=" << assisted
                << " selected_normal_beta=" << selected);
    return selected;
}

bool
TcpHarpCubicV7::GetCongestionPrediction(double& probability) const
{
    if (!m_latestV2FeatureValid)
    {
        return false;
    }

    probability = TcpMlCubic::PredictV2CongestionForFeatures(m_latestV2Features);
    return std::isfinite(probability);
}

void
TcpHarpCubicV7::EnsureStarted(Ptr<TcpSocketState> tcb)
{
    m_tcb = tcb;
    if (m_started)
    {
        return;
    }

    NS_ABORT_MSG_IF(!m_monitorInterval.IsStrictlyPositive(),
                    "TcpHarpCubicV7 MonitorInterval must be positive");
    m_started = true;
    ConnectSocketTrace();
    m_intervalStart = Simulator::Now();
    m_sampleEvent =
        Simulator::Schedule(m_monitorInterval, &TcpHarpCubicV7::SampleInterval, this);
}

void
TcpHarpCubicV7::ConnectSocketTrace()
{
    for (NodeList::Iterator nodeIt = NodeList::Begin();
         nodeIt != NodeList::End() && !m_traceConnected;
         ++nodeIt)
    {
        Ptr<TcpL4Protocol> tcp = (*nodeIt)->GetObject<TcpL4Protocol>();
        if (!tcp)
        {
            continue;
        }

        ObjectVectorValue sockets;
        tcp->GetAttribute("SocketList", sockets);
        for (uint32_t i = 0; i < sockets.GetN(); ++i)
        {
            Ptr<TcpSocketBase> socket = DynamicCast<TcpSocketBase>(sockets.Get(i));
            if (!socket)
            {
                continue;
            }

            PointerValue congestionOps;
            socket->GetAttribute("CongestionOps", congestionOps);
            Ptr<TcpHarpCubicV7> v7 =
                DynamicCast<TcpHarpCubicV7>(congestionOps.GetObject());
            if (PeekPointer(v7) != this)
            {
                continue;
            }

            m_socket = socket;
            m_traceConnected = socket->TraceConnectWithoutContext(
                "Tx",
                MakeCallback(&TcpHarpCubicV7::TxTrace, this));
            break;
        }
    }

    NS_ABORT_MSG_IF(!m_traceConnected,
                    "TcpHarpCubicV7 could not connect to its TCP Tx trace");
}

void
TcpHarpCubicV7::TxTrace(Ptr<const Packet> packet,
                        const TcpHeader& header,
                        Ptr<const TcpSocketBase> socket)
{
    (void)header;
    (void)socket;
    RecordIntervalTraffic(packet->GetSize(), 0, 0.0);
}

void
TcpHarpCubicV7::SampleInterval()
{
    if (!m_tcb)
    {
        return;
    }

    CloseInterval(Simulator::Now(), m_tcb->m_segmentSize, m_tcb->m_cWnd, m_tcb->m_bytesInFlight);
    m_sampleEvent =
        Simulator::Schedule(m_monitorInterval, &TcpHarpCubicV7::SampleInterval, this);
}

void
TcpHarpCubicV7::CloseInterval(Time now,
                              uint32_t segmentSizeBytes,
                              double cwndBytes,
                              double inFlightBytes)
{
    const double duration = (now - m_intervalStart).GetSeconds();
    const double segmentSize = static_cast<double>(segmentSizeBytes);
    // (B) RTT and delivery samples of an interval that spans a HARP path
    // change mix the old and new paths; use none of them for estimation.
    const bool crossesPathChange = m_intervalCrossesPathChange;
    m_intervalCrossesPathChange = false;
    const double sentPackets = segmentSize > 0.0 ? m_bytesSent / segmentSize : 0.0;
    const double ackedPackets = segmentSize > 0.0 ? m_bytesAcked / segmentSize : 0.0;
    const double sendRatePps = duration > 0.0 ? sentPackets / duration : 0.0;
    const double throughputPps = duration > 0.0 ? ackedPackets / duration : 0.0;
    const double sendingRatio =
        throughputPps > 0.0 && sendRatePps < 1000.0 * throughputPps
            ? sendRatePps / throughputPps
            : 1.0;

    double averageRtt = 0.0;
    double latencyGradient = 0.0;
    if (!m_rttSamples.empty())
    {
        averageRtt =
            std::accumulate(m_rttSamples.begin(), m_rttSamples.end(), 0.0) /
            m_rttSamples.size();
        const std::size_t half = m_rttSamples.size() / 2;
        if (half > 0)
        {
            const double firstMean =
                std::accumulate(m_rttSamples.begin(), m_rttSamples.begin() + half, 0.0) /
                half;
            const std::size_t secondCount = m_rttSamples.size() - half;
            const double secondMean =
                std::accumulate(m_rttSamples.begin() + half, m_rttSamples.end(), 0.0) /
                secondCount;
            latencyGradient =
                duration > 0.0 ? (secondMean - firstMean) / duration : 0.0;
        }
        if (!crossesPathChange && (m_minAverageRtt == 0.0 || averageRtt < m_minAverageRtt))
        {
            m_minAverageRtt = averageRtt;
        }
    }

    const double latencyRatio = m_minAverageRtt > 0.0 && averageRtt > 0.0
                                    ? averageRtt / m_minAverageRtt
                                    : 1.0;
    const double currentLossRate =
        sentPackets > 0.0 ? static_cast<double>(m_senderLossEvents) / sentPackets : 0.0;
    const bool validInterval = !crossesPathChange && sentPackets > 0.0 &&
                               throughputPps > 0.0 && !m_rttSamples.empty();

    if (!crossesPathChange && !m_rttSamples.empty())
    {
        const double intervalMinRtt =
            *std::min_element(m_rttSamples.begin(), m_rttSamples.end());
        if (m_minRttSeconds == 0.0 || intervalMinRtt < m_minRttSeconds)
        {
            m_minRttSeconds = intervalMinRtt;
        }
    }
    if (validInterval)
    {
        m_deliveryRateHistory.emplace_back(now.GetSeconds(), throughputPps);
    }
    const double historyStart = now.GetSeconds() - m_bandwidthWindow.GetSeconds();
    while (!m_deliveryRateHistory.empty() &&
           m_deliveryRateHistory.front().first < historyStart)
    {
        m_deliveryRateHistory.pop_front();
    }

    m_estimatedBandwidthPps = EstimateBandwidthPps();
    const bool estimatorReady = m_deliveryRateHistory.size() >= m_warmupIntervals &&
                                m_estimatedBandwidthPps > 0.0 && m_minRttSeconds > 0.0;
    m_latestV2FeatureValid = validInterval && estimatorReady;

    const double cwndPackets = segmentSize > 0.0 ? cwndBytes / segmentSize : 0.0;
    const double inFlightPackets =
        segmentSize > 0.0 ? inFlightBytes / segmentSize : 0.0;
    m_estimatedBdpPackets = m_estimatedBandwidthPps * m_minRttSeconds;
    const double normalizedThroughput =
        m_estimatedBandwidthPps > 0.0 ? throughputPps / m_estimatedBandwidthPps : 0.0;
    const double cwndBdpRatio = cwndPackets / std::max(m_estimatedBdpPackets, 1.0);
    const double inFlightCwndRatio =
        inFlightPackets / std::max(cwndPackets, 1.0);

    m_latestV2Features = {{static_cast<float>(sendingRatio),
                           static_cast<float>(normalizedThroughput),
                           static_cast<float>(latencyGradient),
                           static_cast<float>(latencyRatio),
                           static_cast<float>(m_lossHistory),
                           static_cast<float>(cwndBdpRatio),
                           static_cast<float>(inFlightCwndRatio)}};

    m_lossHistory = 0.8 * m_lossHistory + 0.2 * currentLossRate;
    if (m_retractableLossValid)
    {
        // Track the exact share of loss_history owed to the last counted normal
        // Recovery, so a late HARP revision can remove it after folding.
        m_retractableLossContribution =
            m_retractableLossFolded
                ? 0.8 * m_retractableLossContribution
                : (sentPackets > 0.0 ? 0.2 / sentPackets : 0.0);
        m_retractableLossFolded = true;
    }
    m_intervalStart = now;
    m_bytesSent = 0;
    m_bytesAcked = 0;
    m_senderLossEvents = 0;
    m_rttSamples.clear();
}

double
TcpHarpCubicV7::EstimateBandwidthPps() const
{
    if (m_deliveryRateHistory.empty())
    {
        return 0.0;
    }

    std::vector<double> rates;
    rates.reserve(m_deliveryRateHistory.size());
    for (const auto& sample : m_deliveryRateHistory)
    {
        rates.push_back(sample.second);
    }
    std::sort(rates.begin(), rates.end());
    const std::size_t index =
        std::min(rates.size() - 1,
                 static_cast<std::size_t>(
                     std::ceil(m_bandwidthQuantile * rates.size())) -
                     1);
    return rates[index];
}

} // namespace ns3
