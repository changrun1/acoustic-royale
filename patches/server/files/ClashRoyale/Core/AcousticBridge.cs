using System;
using System.Collections.Generic;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Threading;
using System.Threading.Tasks;
using ClashRoyale.Database;
using ClashRoyale.Files;
using ClashRoyale.Logic;
using ClashRoyale.Logic.Battle;
using ClashRoyale.Logic.Home.Decks.Items;
using ClashRoyale.Protocol.Messages.Server;
using ClashRoyale.Utilities.Netty;
using DotNetty.Buffers;

namespace ClashRoyale.Core
{
    /// <summary>
    /// Links two local servers through the acoustic modem (localhost UDP on each side).
    ///
    /// 6-byte battle frames, 48 bits: type(3) seq(5) body(29) check(11). The check covers the match id and the sender, so
    /// noise that slips past the modem's CRC-16, and frames of another match, are dropped here.
    ///   CARD  body: tick(13) deck(3) x(6) y(7)      x, y in half tiles (500 units)
    ///   ACK   body: slack(8, signed, 8 ms) earlier(16) 0(5); bit i of earlier = card seq-1-i has arrived too
    ///   EMOTE body: tick(13) value1(8) value2(8)    sent twice, never acknowledged, yields to everything else
    ///   SYNC  body: clock(17, 4 ms) epoch(1) delay(8, 4 ms, +256 ms) snr(3); the seq field repeats the last accepted card.
    ///         P2 flips epoch when it moves its clock; P1 then forgets older delays and echoes the bit
    /// 16-byte frames: MATCH_HELLO, MATCH_GO.
    ///
    /// Timing. Clock = the tick the local client would stamp on a card right now (in ms). The client simulates
    /// ClientLeadMs behind that, so a card with tick e can reach the other client until its Clock passes
    /// e + ClientLeadMs. We keep the original 1 s feel (MinExtraTicks = 0) so the extra margin buys repeats and
    /// noise tolerance, and only push the tick later when the link needs more room.
    /// P2 steers its clock until both directions see the same delay.
    ///
    /// UDP to the modem:   frame + [priority, copies, dB louder (signed)], 0 copies = drop it.  UDP from the modem: frame + [copy index, snr dB + 64].
    /// </summary>
    public static class AcousticBridge
    {
        private const int HELLO = 1, CARD = 2, ACK = 3, EMOTE = 4, SYNC = 5, GO = 6;
        private enum Prio : byte { Card = 0, Ack = 1, Match = 2, Emote = 3, Sync = 4, Resend = 5 }  // as in acoustic_core.hpp

        public const int ClientLeadMs = 1000;   // 20 ticks, measured with the 1.9.2 client's own state checksum
        private const int CopyMs = 142;         // airtime of one 6-byte copy
        private const int MatchCopyMs = 194;    // and of one 16-byte copy
        private const int TypicalLagMs = -50;   // server clock minus client tick, until measured
        private const int GuardMs = 100;        // clock error, client stutter
        private const int MinExtraTicks = 0;    // keep the original 1 s feel; the spare time buys repeats against noise

        public static int EstimatedOneWayMs = 260;  // only used to align the very start of a match
        public static int? FixedExtraTicks;         // disables the automatic choice (experiments)
        public static bool Enabled { get; private set; }
        public static int FixedMatchId;             // > 0: same seed every match, so client checksums can be compared (tests)
        public static bool Trace; // --trace: log client simulation ticks against the server clock
        public static int LocalRole { get; private set; } = 1; // 1 = P1 (Blue/Host), 2 = P2 (Red/Guest)
        public static long LocalPlayerId => LocalRole == 1 ? 1L : 2L;
        public static long RemotePlayerId => LocalRole == 1 ? 2L : 1L;
        public static string LocalPlayerName => LocalRole == 1 ? "AudioP1" : "AudioP2";
        public static string RemotePlayerName => LocalRole == 1 ? "AudioP2" : "AudioP1";

        private static UdpClient _udp;
        private static IPEndPoint _txEndPoint;
        private static readonly object _lock = new object();

        // Matchmaking
        private static Player _local, _remote;
        private static bool _matchStarted;
        private static ushort _matchId = 1;
        private static CancellationTokenSource _mmCts;

        // Cards we sent and have not seen acknowledged
        private class Pending { public byte[] Frame; public long FirstMs, LastMs; public int Retries, Copies; }
        private static readonly Dictionary<int, Pending> _pending = new Dictionary<int, Pending>();
        private static int _cardSeq, _emoteSeq, _lastAccepted, _lastExecTick;
        private static readonly Queue<ulong> _seen = new Queue<ulong>();   // whole frames, so a wrapped seq is never a "duplicate"
        private static readonly Dictionary<int, long> _ackSentMs = new Dictionary<int, long>();
        private static readonly bool[] _arrived = new bool[32];            // peer's cards by seq, cleared well ahead of reuse
        private static double _rttMs = 700;
        private static long _lastTxMs, _cardAirUntilMs;                    // when the first copies queued so far are out

        // Clock and link state
        private static readonly Queue<int> _lag = new Queue<int>();        // server clock minus client clock
        private static readonly Queue<int> _delays = new Queue<int>();     // apparent delay of frames from the peer
        private static readonly Queue<int> _snr = new Queue<int>();        // of the peer's heartbeats
        private static int _lastTick;                                      // previous client tick, to measure its real speed
        private static long _lastTickMs;
        private static long _lastSyncRxMs;
        private static int _levelDb;                                       // of our heartbeats, relative to the volume setting; the rest follows when > 0
        private static long _levelMs;                                     // when that last changed
        private static int? _peerDelay;                                    // how late our frames look to the peer
        private static int _budgetDelay = 400;                             // last known value of the above, kept while steering
        private static int _peerSnr = -1;                                  // how well the peer hears us, 0..7
        private static int _penalty;                                       // extra ticks after a card was late or had to be resent
        private static int _steers, _epoch;
        private static long _lastSteerMs;

        private static long NowMs => System.Diagnostics.Stopwatch.GetTimestamp() * 1000 / System.Diagnostics.Stopwatch.Frequency;
        private static int Median(Queue<int> q) { var a = q.OrderBy(v => v).ToArray(); return a.Length == 0 ? 0 : a[a.Length / 2]; }
        private static void Push(Queue<int> q, int v, int max) { q.Enqueue(v); while (q.Count > max) q.Dequeue(); }
        private static int ClockMs(LogicBattle b) => b.ElapsedMs - (_lag.Count >= 3 ? Median(_lag) : TypicalLagMs);

        public static void Configure(string role, string txHostPort, int rxPort)
        {
            Enabled = true;
            LocalRole = role.ToLower() == "p2" ? 2 : 1;
            var parts = txHostPort.Split(':');
            _txEndPoint = new IPEndPoint(IPAddress.Parse(parts[0]), int.Parse(parts[1]));
            _udp = new UdpClient(rxPort);
            Console.WriteLine($"[ACOUSTIC] Role=P{LocalRole} | bridge RX :{rxPort} TX {_txEndPoint} | extra ticks {FixedExtraTicks?.ToString() ?? "auto"}");
            Task.Run(ReceiveLoop);
            Task.Run(RetransmitLoop);
            Task.Run(SyncLoop);
        }

        private static void Send(byte[] frame, Prio prio, int copies)
        {
            var d = new byte[frame.Length + 3];
            Array.Copy(frame, d, frame.Length);
            d[frame.Length] = (byte)prio;
            d[frame.Length + 1] = (byte)copies;
            d[frame.Length + 2] = (byte)(sbyte)(prio == Prio.Sync ? _levelDb : Math.Max(0, _levelDb));
            try { if (copies > 0) _lastTxMs = NowMs; _udp.Send(d, d.Length, _txEndPoint); }
            catch (Exception ex) { Console.WriteLine($"[ACOUSTIC] UDP TX error: {ex.Message}"); }
        }

        // ------------------------------------------------------------------ frame packing
        private static int Crc(IEnumerable<byte> data)
        {
            int c = 0x1D0F;
            foreach (var b in data)
            {
                c ^= b << 8;
                for (int i = 0; i < 8; i++) c = (c & 0x8000) != 0 ? ((c << 1) ^ 0x1021) & 0xFFFF : (c << 1) & 0xFFFF;
            }
            return c;
        }

        private static int Check(ulong v37, int senderRole) => Crc(new[]
        {
            (byte)(_matchId >> 8), (byte)_matchId, (byte)senderRole,
            (byte)(v37 >> 32), (byte)(v37 >> 24), (byte)(v37 >> 16), (byte)(v37 >> 8), (byte)v37
        }) & 0x7FF;

        private static byte[] Pack(int type, int seq, uint body29)
        {
            ulong v = ((ulong)type << 34) | ((ulong)(seq & 31) << 29) | body29;
            v = (v << 11) | (uint)Check(v, LocalRole);
            var f = new byte[6];
            for (int i = 0; i < 6; i++) f[i] = (byte)(v >> (40 - 8 * i));
            return f;
        }

        private static bool Unpack(byte[] f, out int type, out int seq, out uint body, out ulong raw)
        {
            raw = 0;
            for (int i = 0; i < 6; i++) raw = (raw << 8) | f[i];
            ulong v = raw >> 11;
            type = (int)(v >> 34);
            seq = (int)(v >> 29) & 31;
            body = (uint)(v & 0x1FFFFFFF);
            return (int)(raw & 0x7FF) == Check(v, 3 - LocalRole);
        }

        // ------------------------------------------------------------------ background loops
        private static int SnrCode(int db) => db < -3 ? 0 : db < 0 ? 1 : db < 3 ? 2 : db < 6 ? 3 : db < 9 ? 4 : db < 12 ? 5 : db < 18 ? 6 : 7;

        private static async Task SyncLoop()
        {
            await Task.Delay(LocalRole == 2 ? 450 : 50); // alternate with the peer
            while (true)
            {
                await Task.Delay(_steers < 4 ? 600 : 900); // settle the clocks quickly at the start of a match
                lock (_lock)
                {
                    var b = _local?.Battle;
                    if (!_matchStarted || b == null || !b.IsRunning || NowMs - _lastTxMs < 350) continue;
                    uint clock = (uint)Math.Clamp(ClockMs(b) / 4, 0, (1 << 17) - 1);
                    uint delay = _delays.Count > 0 ? (uint)Math.Clamp((Median(_delays) + 256) / 4, 1, 255) : 0;
                    // Only frames that were decoded have an SNR: silence where heartbeats should be means a bad link, not the last good value
                    uint snr = (uint)SnrCode(_snr.Count > 0 ? Median(_snr) : 99);
                    if (NowMs - _lastSyncRxMs > 4000)
                    {
                        snr = Math.Min(snr, 1);
                        if (_peerSnr <= 2) Louder();   // both deaf. If the peer heard us well, more volume would only drown it out here
                    }
                    Send(Pack(SYNC, _lastAccepted, (clock << 12) | ((uint)_epoch << 11) | (delay << 3) | snr), Prio.Sync, BudgetCopies() > 1 ? 2 : 1);
                }
            }
        }

        private static async Task RetransmitLoop()
        {
            while (true)
            {
                await Task.Delay(30);
                lock (_lock)
                {
                    long now = NowMs;
                    foreach (var kv in _pending.ToArray())
                    {
                        var p = kv.Value;
                        if (now - p.LastMs < _rttMs + CopyMs * (p.Copies - 2) + 180) continue; // a later copy brings a later ACK
                        if (p.Retries >= 8)
                        {
                            _pending.Remove(kv.Key);
                            Console.WriteLine($"[CARD] seq={kv.Key} LOST after {p.Retries} retries");
                            continue;
                        }
                        p.Retries++;
                        p.LastMs = now;
                        p.Copies = 2;
                        SetLevel(Math.Max(0, _levelDb));
                        _penalty = Math.Min(8, _penalty + 3);
                        Console.WriteLine($"[CARD] seq={kv.Key} no ACK, resending (#{p.Retries})");
                        Send(p.Frame, Prio.Resend, p.Copies);
                    }
                }
            }
        }

        private static async Task ReceiveLoop()
        {
            while (true)
            {
                try
                {
                    var d = (await _udp.ReceiveAsync()).Buffer;
                    if (d.Length != 8 && d.Length != 18) continue;
                    int n = d.Length - 2, copy = d[n], snr = d[n + 1] - 64;
                    var f = d.Take(n).ToArray();
                    if (n == 6) HandleBattleFrame(f, copy, snr);
                    else HandleMatchFrame(f, copy);
                }
                catch (Exception ex)
                {
                    Console.WriteLine($"[ACOUSTIC] RX error: {ex.Message}");
                    await Task.Delay(200);
                }
            }
        }

        // ------------------------------------------------------------------ matchmaking
        public static (int classId, int instanceId) DecodeCardId(int cardId)
        {
            int idx = cardId - 1;
            int nChar = Csv.Tables.Get(Csv.Files.SpellsCharacters).Count();
            int nBldg = Csv.Tables.Get(Csv.Files.SpellsBuildings).Count();
            if (idx < nChar) return (26, idx);
            idx -= nChar;
            if (idx < nBldg) return (27, idx);
            idx -= nBldg;
            return (28, idx);
        }

        private static byte[] BuildHello(Player local)
        {
            var f = new byte[16];
            f[0] = HELLO;
            f[1] = (byte)LocalRole;
            f[2] = (byte)(_matchId >> 8);
            f[3] = (byte)_matchId;
            f[4] = (byte)Math.Clamp(local.Home.ExpLevel, 1, 13);
            f[5] = (byte)Math.Clamp(local.Home.Arena.CurrentArena, 1, 11);
            for (int i = 0; i < 8; i++) f[6 + i] = (byte)Card.Id(local.Home.Deck[i].ClassId, local.Home.Deck[i].InstanceId);
            int c = Crc(f.Take(14));
            f[14] = (byte)(c >> 8);
            f[15] = (byte)c;
            return f;
        }

        private static byte[] BuildGo(Player p1, int elapsedMs)
        {
            // Carries P1's deck so P2 can start from this frame alone, and the battle clock for a late P2
            var f = new byte[16];
            f[0] = GO;
            f[1] = (byte)(_matchId >> 8);
            f[2] = (byte)_matchId;
            f[3] = (byte)Math.Clamp(p1.Home.ExpLevel, 1, 13);
            f[4] = (byte)Math.Clamp(p1.Home.Arena.CurrentArena, 1, 11);
            for (int i = 0; i < 8; i++) f[5 + i] = (byte)Card.Id(p1.Home.Deck[i].ClassId, p1.Home.Deck[i].InstanceId);
            int e = Math.Clamp(elapsedMs, 0, 65535);
            f[13] = (byte)(e >> 8);
            f[14] = (byte)e;
            f[15] = (byte)Crc(f.Take(15));
            return f;
        }

        private static void ResetMatchState()
        {
            _matchStarted = false;
            _remote = null;
            _pending.Clear(); _seen.Clear(); _ackSentMs.Clear(); Array.Clear(_arrived, 0, 32); _lag.Clear(); _delays.Clear(); _snr.Clear();
            _peerDelay = null; _budgetDelay = 400; _peerSnr = -1; _penalty = 0; _steers = 0; _epoch = 0;
            _cardSeq = 0; _emoteSeq = 0; _lastAccepted = 0; _lastExecTick = 0; _lastTick = 0; _lastTickMs = 0; _lastSyncRxMs = 0; _levelDb = Math.Max(0, _levelDb); _levelMs = NowMs;
        }

        public static void OnBattleEnded()
        {
            lock (_lock)
            {
                _mmCts?.Cancel();
                ResetMatchState();
                _local = null;
                Console.WriteLine("[ACOUSTIC] Battle ended, state reset.");
            }
        }

        public static void OnLocalMatchmakeStart(Player local)
        {
            CancellationTokenSource cts;
            lock (_lock)
            {
                _mmCts?.Cancel();
                _mmCts = cts = new CancellationTokenSource();
                ResetMatchState();
                _local = local;
                if (LocalRole == 1) _matchId = FixedMatchId > 0 ? (ushort)FixedMatchId : (ushort)((Environment.TickCount & 0x7FFF) | 1);
                Console.WriteLine($"[ACOUSTIC] {LocalPlayerName} tapped BATTLE, calling the other side...");
            }
            Task.Run(async () =>
            {
                while (!cts.IsCancellationRequested)
                {
                    lock (_lock)
                    {
                        if (_matchStarted || _local == null) break;
                        Louder();   // in steps, while nobody answers
                        Send(BuildHello(_local), Prio.Match, 4);
                    }
                    try { await Task.Delay(LocalRole == 1 ? 930 : 1130, cts.Token); } catch { break; }
                }
            });
        }

        public static void OnLocalMatchmakeCancel(Player local)
        {
            lock (_lock)
            {
                _mmCts?.Cancel();
                if (_local == local) _local = null;
                Console.WriteLine("[ACOUSTIC] Matchmaking cancelled.");
            }
        }

        private static Player BuildVirtualRemotePlayer(byte[] cardIds, int expLevel, int arena)
        {
            var remote = new Player(RemotePlayerId);
            remote.Device = null; // Virtual placeholder: no local TCP socket!
            remote.Home.Name = RemotePlayerName;
            remote.Home.NameSet = 2;
            remote.Home.ExpLevel = expLevel;
            remote.Home.Arena.CurrentArena = arena;
            remote.Home.Arena.Trophies = 2600;
            remote.Home.Deck.Clear();
            for (int i = 0; i < 8; i++)
            {
                var (cls, inst) = DecodeCardId(cardIds[i] > 0 ? cardIds[i] : (i + 1));
                var c = new Card(cls, inst, false, 100);
                c.Level = PlayerDb.TournamentLevel(c.CardRarity);
                remote.Home.Deck.Add(c);
                foreach (var d in remote.Home.Decks) d[i] = c.GlobalId;
            }
            return remote;
        }

        private static void StartLocalBattle(Player local, int arena, byte[] remoteCards, int remoteExpLevel, int initialElapsedMs)
        {
            var remote = BuildVirtualRemotePlayer(remoteCards, remoteExpLevel, arena);
            var battle = new LogicBattle(false, arena + 1) { StartTimestamp = 1700000000 + _matchId, BattleId = _matchId };
            battle.Add(LocalRole == 1 ? local : remote);   // index 0 = P1 (Blue)
            battle.Add(LocalRole == 1 ? remote : local);   // index 1 = P2 (Red)
            local.Battle = battle;
            remote.Battle = battle;
            _remote = remote;
            local.Device.LastSectorCommand = DateTime.UtcNow;
            _lastSyncRxMs = NowMs;
            Console.WriteLine($"[ACOUSTIC] >>> BATTLE START (matchId={_matchId}, arena={arena + 1}, P{LocalRole}, initMs={initialElapsedMs}) <<<");
            battle.Start(initialElapsedMs);
        }

        private static void HandleMatchFrame(byte[] f, int copy)
        {
            lock (_lock)
            {
                if (f[0] == HELLO)
                {
                    if (f[1] != 3 - LocalRole || Crc(f.Take(14)) != ((f[14] << 8) | f[15])) return;
                    if (_matchStarted)
                    {
                        // P2 missed GO: repeat it with the current battle clock
                        if (LocalRole == 1 && _local?.Battle != null && _local.Battle.BattleSeconds < 10)
                            Send(BuildGo(_local, _local.Battle.ElapsedMs), Prio.Match, 4);
                        return;
                    }
                    if (_local == null) return; // not waiting for a match
                    if (LocalRole == 2)
                    {
                        _matchId = (ushort)((f[2] << 8) | f[3]);
                        Send(BuildHello(_local), Prio.Match, 4);
                        return;
                    }
                    _matchStarted = true;
                    _mmCts?.Cancel();
                    var local = _local;
                    var cards = f.Skip(6).Take(8).ToArray();
                    int lvl = f[4], arena = local.Home.Arena.CurrentArena;
                    Send(BuildGo(local, 0), Prio.Match, 4);
                    Console.WriteLine($"[ACOUSTIC] Matched (matchId={_matchId}), starting in {EstimatedOneWayMs} ms");
                    Task.Delay(EstimatedOneWayMs).ContinueWith(_ => { lock (_lock) StartLocalBattle(local, arena, cards, lvl, 0); });
                }
                else if (f[0] == GO)
                {
                    if (LocalRole != 2 || _matchStarted || _local == null || f[15] != (byte)Crc(f.Take(15))) return;
                    _matchStarted = true;
                    _mmCts?.Cancel();
                    _matchId = (ushort)((f[1] << 8) | f[2]);
                    int p1Ms = (f[13] << 8) | f[14];
                    StartLocalBattle(_local, Math.Max(1, (int)f[4]), f.Skip(5).Take(8).ToArray(), Math.Max(1, (int)f[3]),
                        (p1Ms > 0 ? p1Ms + EstimatedOneWayMs : 0) + copy * MatchCopyMs);
                }
            }
        }

        // ------------------------------------------------------------------ battle
        public static int QuantizeX(int x) => Math.Clamp((x + 250) / 500, 0, 63) * 500;
        public static int QuantizeY(int y) => Math.Clamp((y + 250) / 500, 0, 127) * 500;

        /// <summary>Every message of the local client carries its tick: learn how far it runs behind the server clock.</summary>
        public static void OnClientTick(LogicBattle battle, int tick)
        {
            if (battle == null || tick <= 0) return;
            lock (_lock)
            {
                long now = NowMs;
                int lag = battle.ElapsedMs - tick * 50;
                if (_lastTickMs == 0 || tick <= _lastTick) { _lastTick = tick; _lastTickMs = now; return; }
                long dtWall = now - _lastTickMs;
                if (dtWall < 500) return;   // need at least 0.5 s so single-tick jitter cannot fool the speed check
                int dtGame = (tick - _lastTick) * 50;
                _lastTick = tick;
                _lastTickMs = now;
                // Ignore ticks while loading (client fast-forwards at ~2.5x to catch up), stuttering, or settling after a clock move
                if (Math.Abs(dtGame - dtWall) > Math.Max(150, dtWall / 6)) return;
                if (now - _lastSteerMs <= 3000 || Math.Abs(lag) > 600) return;
                Push(_lag, lag, 5);
            }
        }

        // Repeats the peer may need before it can decode us, judged by how well it hears us. One is always allowed for:
        // a cough or a click takes out a copy on any link. (The reported SNR includes reverberation and tops out near 5 dB in
        // some rooms; above 3 dB the first copy practically always decodes.)
        private static int BudgetCopies() => _peerSnr >= 3 ? 1 : _peerSnr == 2 || _peerSnr < 0 ? 2 : 4;

        /// <summary>
        /// Picks the tick at which both clients play the card: as early as the link allows, later when the link is poor.
        /// P1 uses even and P2 odd ticks, so two cards never share a tick and both clients apply them in the same order.
        /// </summary>
        public static int ChooseExecTick(int clientTick)
        {
            lock (_lock)
            {
                int queued = (int)Math.Max(0, _cardAirUntilMs - NowMs);   // behind the card played just before
                int need = queued + _budgetDelay + CopyMs * BudgetCopies() + GuardMs - ClientLeadMs;
                int extra = FixedExtraTicks ?? Math.Clamp((int)Math.Ceiling(need / 50.0) + _penalty, MinExtraTicks, 30);
                // If this client is still catching up from loading or a stutter, clientTick lags ClockMs: base the deadline on the faster of the two
                int clockTick = _local?.Battle != null ? (ClockMs(_local.Battle) + 49) / 50 : clientTick;
                int refTick = FixedExtraTicks.HasValue ? clientTick : Math.Max(clientTick, clockTick);
                int t = Math.Max(refTick + extra, _lastExecTick + 1);  // never overtake our previous card (Mirror copies it)
                return _lastExecTick = (t & 1) == LocalRole - 1 ? t : t + 1;
            }
        }

        public static void OnLocalDoSpell(Player local, int execTick, int clientTick, int deckIdx, int x, int y)
        {
            lock (_lock)
            {
                _cardSeq = _cardSeq % 31 + 1;
                uint body = ((uint)(execTick & 0x1FFF) << 16) | ((uint)(deckIdx & 7) << 13) | ((uint)(x / 500) << 7) | (uint)(y / 500);
                var f = Pack(CARD, _cardSeq, body);
                // Use all the time there is for repeats, down to one that will arrive about when it is needed: rounding and
                // penalties often leave more than the budget asked for, and only a long enough row outlasts a knock on the table
                int spare = execTick * 50 + ClientLeadMs - ClockMs(local.Battle) - (int)Math.Max(0, _cardAirUntilMs - NowMs) - _budgetDelay;
                int copies = Math.Clamp(Math.Max(1 + BudgetCopies(), 1 + (spare + 40) / CopyMs), 2, 6);
                _pending[_cardSeq] = new Pending { Frame = f, FirstMs = NowMs, LastMs = NowMs, Copies = copies };
                _cardAirUntilMs = Math.Max(_cardAirUntilMs, NowMs) + CopyMs;
                Send(f, Prio.Card, copies);
                Console.WriteLine($"[CARD TX] seq={_cardSeq} tick={execTick} ({execTick - clientTick:+0;-0;0}) copies={copies} deck={deckIdx} pos=({x},{y}) | peer hears us: snr code {_peerSnr}, delay {_budgetDelay} ms, spare {spare} ms, heartbeats {_levelDb:+0;-0;0} dB");
            }
        }

        public static void OnLocalEmote(Player local, int tick, int val1, int val2)
        {
            lock (_lock)
            {
                _emoteSeq = _emoteSeq % 31 + 1;
                uint body = ((uint)(tick & 0x1FFF) << 16) | ((uint)(val1 & 0xFF) << 8) | (uint)(val2 & 0xFF);
                Send(Pack(EMOTE, _emoteSeq, body), Prio.Emote, 2);
            }
        }

        private static bool Duplicate(ulong raw)
        {
            if (_seen.Contains(raw)) return true;
            _seen.Enqueue(raw);
            if (_seen.Count > 48) _seen.Dequeue();
            return false;
        }

        private static void Acked(int seq, string how)
        {
            if (!_pending.TryGetValue(seq, out var p)) return;
            _pending.Remove(seq);
            Send(p.Frame, Prio.Resend, 0);   // no need for the remaining repeats
            long rtt = NowMs - p.FirstMs;
            if (p.Retries == 0 && how == "ACK") _rttMs += 0.25 * (rtt - _rttMs);
            Console.WriteLine($"[CARD] seq={seq} confirmed by {how} after {rtt} ms (retries {p.Retries})");
        }

        private static void HandleBattleFrame(byte[] f, int copy, int snr)
        {
            lock (_lock)
            {
                var battle = _local?.Battle;
                // Not in the battle yet: stay silent, so the peer keeps resending instead of believing we took the card
                if (!_matchStarted || battle == null || _remote == null) return;
                if (!Unpack(f, out int type, out int seq, out uint body, out ulong raw))
                {
                    if (Trace) Console.WriteLine("[ACOUSTIC] frame failed the match check, dropped");
                    return;
                }
                if (type == SYNC || _snr.Count == 0) Push(_snr, snr, 5);
                int clock = ClockMs(battle);

                if (type == CARD)
                {
                    int tick = (int)(body >> 16) & 0x1FFF, deck = (int)(body >> 13) & 7;
                    int x = (int)((body >> 7) & 63) * 500, y = (int)(body & 127) * 500;
                    int slack = tick * 50 + ClientLeadMs - clock;
                    bool dup = Duplicate(raw);
                    if (!dup)
                    {
                        var card = _remote.Home.Deck[deck];
                        battle.QueueCommand(_local.Home.Id, RemoteCardBytes(tick, deck, card.ClassId, card.InstanceId, x, y));
                        _lastAccepted = seq;
                        _arrived[seq] = true;
                        for (int i = 1; i <= 10; i++) _arrived[(seq + i - 1) % 31 + 1] = false;
                        Console.WriteLine($"[CARD RX] seq={seq} tick={tick} copy={copy + 1} snr={snr}dB slack={slack}ms{(slack < 0 ? " LATE" : "")} card={card.ClassId}:{card.InstanceId} pos=({x},{y})");
                    }
                    if (!dup || !_ackSentMs.TryGetValue(seq, out var t) || NowMs - t > 400)
                    {
                        _ackSentMs[seq] = NowMs;
                        uint body2 = (uint)(byte)(sbyte)Math.Clamp(slack / 8, -127, 127) << 21;
                        for (int i = 0; i < 16; i++)
                            if (_arrived[(seq - 2 - i + 62) % 31 + 1]) body2 |= 1u << (5 + i);
                        Send(Pack(ACK, seq, body2), Prio.Ack, BudgetCopies() > 1 ? 2 : 1);
                    }
                }
                else if (type == ACK)
                {
                    int slack = (sbyte)(byte)(body >> 21) * 8;
                    if (_pending.ContainsKey(seq)) _penalty = slack < GuardMs / 2 ? Math.Min(8, _penalty + 2) : Math.Max(0, _penalty - 1);
                    Acked(seq, "ACK");
                    for (int i = 0; i < 16; i++)
                        if ((body >> (5 + i) & 1) != 0) Acked((seq - 2 - i + 62) % 31 + 1, "a later ACK");
                }
                else if (type == SYNC)
                {
                    if (seq > 0) Acked(seq, "SYNC");
                    int peerClock = (int)(body >> 12) * 4 + 2, epoch = (int)(body >> 11) & 1, d = (int)(body >> 3) & 255;
                    if (LocalRole == 1 && epoch != _epoch) { _epoch = epoch; _delays.Clear(); }
                    _peerSnr = (int)(body & 7);
                    _lastSyncRxMs = NowMs;
                    AdjustLevel();
                    if (Math.Abs(clock - peerClock) > 5000) return;
                    Push(_delays, clock - peerClock - copy * CopyMs, 5);
                    if (d > 0 && epoch == _epoch)
                    {
                        int est = d * 4 - 256;
                        // 8-bit delay saturates at +764 ms: infer larger positive skew from our own unclamped delay and RTT
                        if (d == 255 && _delays.Count > 0) est = Math.Max(est, (int)_rttMs - Median(_delays));
                        _peerDelay = est;
                        _budgetDelay = est;
                    }
                    if (LocalRole == 2) Steer(battle);
                }
                else if (type == EMOTE && !Duplicate(raw) && _local.Device != null)
                {
                    _ = new BattleEventMessage(_local.Device)
                    {
                        Type = 3,
                        Tick = (int)(body >> 16) & 0x1FFF,
                        Value1 = (int)(body >> 8) & 255,
                        Value2 = (int)body & 255,
                        HighId = 0,
                        LowId = (int)RemotePlayerId
                    }.SendAsync();
                }
            }
        }

        private static void SetLevel(int db)
        {
            if (db == _levelDb) return;
            _levelDb = db;
            _levelMs = NowMs;
            if (Trace) Console.WriteLine($"[VOLUME] heartbeats {db:+0;-0;0} dB (peer's snr code {_peerSnr})");
        }

        private static void Louder()
        {
            if (_levelDb < 0) SetLevel(0);
            else if (NowMs - _levelMs > 4000) SetLevel(Math.Min(6, _levelDb + 2));
        }

        /// <summary>
        /// Every speaker, microphone and volume setting is different, so the peer's report decides how loud we are.
        /// Heartbeats are most of what one hears during a match, and losing one does no harm: send them only as loud as the peer
        /// needs. Cards and ACKs never go below the volume setting, and everything gets louder when the peer hears us badly.
        /// </summary>
        private static void AdjustLevel()
        {
            bool settled = NowMs - _levelMs > 4000;   // the peer reports a median over ~4 s
            if (_peerSnr <= 2) Louder();
            else if (_peerSnr == 3 && _levelDb < 0) SetLevel(Math.Min(0, _levelDb + 3));
            else if (_peerSnr >= 5 && settled) SetLevel(Math.Max(-12, _levelDb - 2));
        }

        /// <summary>P2 moves its clock until frames look equally late in both directions (NTP style, no latency constant).</summary>
        private static void Steer(LogicBattle battle)
        {
            if (_peerDelay == null || _delays.Count < 2 || NowMs - _lastSteerMs < (_steers < 2 ? 1500 : 4000)) return;
            int err = (Median(_delays) - _peerDelay.Value) / 2;   // > 0: our clock is ahead
            if (Math.Abs(err) < 40) return;
            int step = -Math.Clamp(_steers < 2 ? err : err / 2, -400, 400);
            battle.ShiftClockMs(step);
            _delays.Clear();          // both measurements are stale now
            _peerDelay = null;
            _epoch ^= 1;
            _lastSteerMs = NowMs;
            _steers++;
            Console.WriteLine($"[CLOCK] moved by {step:+0;-0} ms (error {err:+0;-0} ms)");
        }

        private static byte[] RemoteCardBytes(int tick, int deck, int classId, int instId, int x, int y)
        {
            var buf = Unpooled.Buffer(32);
            buf.WriteVInt(1); // DoSpellCommand
            buf.WriteVInt(tick);
            buf.WriteVInt(0); // checksum, not verified by the 1.9.2 client
            buf.WriteVInt(0); // sender high id
            buf.WriteVInt((int)RemotePlayerId);
            buf.WriteVInt(deck);
            buf.WriteVInt(classId);
            buf.WriteVInt(instId);
            buf.WriteVInt(-1); // spell index, always -1 in 1.9.2
            buf.WriteVInt(1);  // enemy flag
            buf.WriteVInt(Card.Id(classId, instId));
            buf.WriteVInt(0);  // troop level, always 0 here
            buf.WriteVInt(x);
            buf.WriteVInt(y);
            var bytes = new byte[buf.ReadableBytes];
            buf.ReadBytes(bytes);
            buf.Release();
            return bytes;
        }
    }
}
