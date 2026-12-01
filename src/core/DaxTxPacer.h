#pragma once

#include "DaxTxAudioPermit.h"
#include "TxCoordinator.h"

#include <QByteArray>
#include <QVector>

#include <algorithm>
#include <utility>

namespace AetherSDR {

// Releases radio-native DAX TX packets (PCC 0x0123, 128 mono samples @ 24 kHz
// = 5.333 ms) to the radio on the 24 kHz sample clock, keeping a fixed lead
// of audio buffered IN THE RADIO rather than in the client.
//
// Why: the DAX bridge / TCI hand audio over in bursts (their readers run on
// GUI-thread timers), and sending each packet the moment it is built lets the
// radio's small DAX TX buffer run dry between bursts. The radio then inserts
// whole packets of silence — measured on a FLEX-6700 (fw 4.1.5) as timing
// steps of exactly k x 5.33 ms in the transmitted audio, harmless for a tone
// and fatal for OFDM/PSK data frames. Holding the cushion client-side smooths
// the bridge's bursts but leaves the radio's buffer exposed to network jitter
// (the same steps persisted over Wi-Fi), so the first kLeadPackets of a
// stream are sent at once and the rest follow the sample clock.
//
// Not thread-safe: owned and driven by AudioEngine on its own thread. Header
// only, with an injected clock, so the schedule can be unit tested without
// QtMultimedia.
class DaxTxPacer {
public:
    static constexpr qint64 kSampleRate = 24000;
    static constexpr qint64 kSamplesPerPacket = 128;
    // Cushion kept in the radio: ~53 ms.
    static constexpr qint64 kLeadPackets = 10;
    // Client-side backlog bound: ~341 ms. Beyond it the oldest packet goes.
    static constexpr int kMaxQueuePackets = 64;
    static constexpr qint64 kNsPerSecond = 1000000000LL;
    static constexpr qint64 kLeadNs =
        kLeadPackets * kSamplesPerPacket * kNsPerSecond / kSampleRate;

    struct Packet {
        QByteArray payload;
        TxCoordinator::Context context;
        // The stream incarnation that admitted this packet (see
        // DaxTxAudioPermit.h): a later grant never revives a queued packet.
        DaxTxAudioPermit permit;
    };

    // Returns true when the oldest queued packet had to be dropped.
    bool enqueue(Packet packet, qint64 nowNs)
    {
        bool droppedOldest = false;
        if (m_queue.size() >= kMaxQueuePackets) {
            m_queue.removeFirst();
            ++m_droppedPackets;
            droppedOldest = true;
        }
        m_queue.append(std::move(packet));
        m_lastEnqueueNs = nowNs;
        return droppedOldest;
    }

    // Packets to send now. `packetCount` is the engine's shared 4-bit VITA-49
    // counter; it is stamped at release so the sequence on the wire stays
    // monotonic whatever else was sent while the packet waited.
    QVector<Packet> takeDue(qint64 nowNs, qint64 authorityNowMs, quint8& packetCount)
    {
        QVector<Packet> out;

        // Never send for an over that has ended or a stream that was revoked.
        const qsizetype before = m_queue.size();
        m_queue.removeIf([authorityNowMs](const Packet& packet) {
            return !packet.context.permitsDispatch(authorityNowMs)
                || !packet.permit.permits();
        });
        m_droppedPackets += static_cast<quint64>(before - m_queue.size());

        if (!m_primed) {
            if (m_queue.isEmpty()) {
                return out;
            }
            // Start once a full lead is waiting. A shorter remainder whose
            // source has gone quiet for a whole lead (the tail of an over that
            // arrived after a re-prime) is sent as it is rather than held back
            // to be transmitted at the head of the next over.
            const bool leadReady = m_queue.size() >= kLeadPackets;
            const bool sourceIdle = (nowNs - m_lastEnqueueNs) >= kLeadNs;
            if (!leadReady && !sourceIdle) {
                return out;
            }
            m_primed = true;
            m_sent = 0;
            m_anchorNs = nowNs;
        }

        // Packets the radio should hold by now: the lead plus real time.
        const qint64 due = kLeadPackets
            + (nowNs - m_anchorNs) * kSampleRate / (kSamplesPerPacket * kNsPerSecond);
        while (m_sent < due && !m_queue.isEmpty()) {
            Packet packet = m_queue.takeFirst();
            stampPacketCount(packet.payload, packetCount);
            packetCount = static_cast<quint8>((packetCount + 1) & 0x0F);
            out.append(std::move(packet));
            ++m_sent;
            ++m_packetsSent;
        }

        // Fell behind real time by the whole lead (the source stopped or the
        // bridge stalled): the radio's cushion is gone, so re-prime.
        if (m_queue.isEmpty() && m_sent < due - kLeadPackets) {
            m_primed = false;
            ++m_underruns;
        }
        return out;
    }

    void clear()
    {
        m_queue.clear();
        m_primed = false;
        m_sent = 0;
    }

    // Nothing queued and no stream in progress: the owner may stop its timer.
    bool idle() const { return m_queue.isEmpty() && !m_primed; }
    bool primed() const { return m_primed; }
    int queueDepth() const { return static_cast<int>(m_queue.size()); }
    quint64 packetsSent() const { return m_packetsSent; }
    quint64 droppedPackets() const { return m_droppedPackets; }
    quint64 underruns() const { return m_underruns; }

private:
    // VITA-49 header word 0 is big-endian; the 4-bit packet count is the low
    // nibble of its second byte (bits 19..16).
    static void stampPacketCount(QByteArray& packet, quint8 packetCount)
    {
        if (packet.size() < 4) {
            return;
        }
        char* bytes = packet.data();
        bytes[1] = static_cast<char>(
            (static_cast<quint8>(bytes[1]) & 0xF0) | (packetCount & 0x0F));
    }

    QVector<Packet> m_queue;
    qint64 m_anchorNs{0};
    qint64 m_lastEnqueueNs{0};
    qint64 m_sent{0};
    bool m_primed{false};
    quint64 m_packetsSent{0};
    quint64 m_droppedPackets{0};
    quint64 m_underruns{0};
};

} // namespace AetherSDR
