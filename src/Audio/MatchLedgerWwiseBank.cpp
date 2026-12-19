#include "Audio/MatchLedgerWwiseBank.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <numbers>
#include <span>
#include <string>

// Layouts follow bnnm's wwiser (wparser.py) for bank version 120.
namespace MatchLedger::WwiseBank {

    namespace {

        constexpr std::uint32_t BankVersion = 120;
        constexpr std::uint32_t LargestTables = 1u << 20;
        constexpr std::uint32_t LargestBank = 256u << 20;

        // Mix properties (AkPropID, versions 114 to 126).
        enum Prop : std::uint8_t {
            Volume = 0x00,
            Pitch = 0x02,
            LowPass = 0x03,
            HighPass = 0x04,
            BusVolume = 0x05,
            MakeUpGain = 0x06,
            DelayTime = 0x0F,
            TransitionTime = 0x10,
            Loop = 0x3A,
            InitialDelay = 0x3B,
        };

        class Bytes {
        public:
            explicit Bytes(std::span<const std::uint8_t> data) : data_(data) {}

            template<class T>
            T Get() {
                T value{};
                if (failed_ || data_.size() - at_ < sizeof(T)) {
                    failed_ = true;
                    return value;
                }
                std::memcpy(&value, data_.data() + at_, sizeof(T));
                at_ += sizeof(T);
                return value;
            }

            std::uint8_t U8() {
                return Get<std::uint8_t>();
            }

            std::uint16_t U16() {
                return Get<std::uint16_t>();
            }

            std::uint32_t U32() {
                return Get<std::uint32_t>();
            }

            float F32() {
                return Get<float>();
            }

            // Seven bits a byte, the highest first; a set top bit means another byte follows.
            std::uint32_t Var() {
                std::uint8_t byte = U8();
                std::uint32_t value = byte & 0x7F;
                for (int more = 0; (byte & 0x80) && more < 4; ++more) {
                    byte = U8();
                    value = (value << 7) | (byte & 0x7F);
                }
                return value;
            }

            void Skip(std::size_t count) {
                if (failed_ || data_.size() - at_ < count) {
                    failed_ = true;
                    return;
                }
                at_ += count;
            }

            std::size_t At() const {
                return at_;
            }

            bool Failed() const {
                return failed_;
            }

            bool Done() const {
                return !failed_ && at_ == data_.size();
            }

        private:
            std::span<const std::uint8_t> data_;
            std::size_t at_ = 0;
            bool failed_ = false;
        };

        // A property value is a float or an integer in the same four bytes; integers are small enough that their
        // bits read as a float would be denormal.
        float TimeOf(std::uint32_t bits) {
            if (bits && !(bits & 0x7F800000u)) return static_cast<float>(static_cast<std::int32_t>(bits)) / 1000.0f;
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof(value));
            return value;
        }

        float FloatOf(std::uint32_t bits) {
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof(value));
            return value;
        }

        struct Props {
            std::vector<std::pair<std::uint8_t, std::uint32_t>> values;
            std::vector<std::pair<std::uint8_t, std::pair<std::uint32_t, std::uint32_t>>> ranges;

            void Read(Bytes& in) {
                const std::uint8_t count = in.U8();
                values.resize(count);
                for (auto& value : values)
                    value.first = in.U8();
                for (auto& value : values)
                    value.second = in.U32();

                const std::uint8_t ranged = in.U8();
                ranges.resize(ranged);
                for (auto& range : ranges)
                    range.first = in.U8();
                for (auto& range : ranges) {
                    range.second.first = in.U32();
                    range.second.second = in.U32();
                }
            }

            const std::uint32_t* Value(std::uint8_t id) const {
                for (const auto& [key, bits] : values) {
                    if (key == id) return &bits;
                }
                return nullptr;
            }

            Ranged Float(std::uint8_t id) const {
                Ranged out;
                if (const auto* bits = Value(id)) out.value = FloatOf(*bits);
                for (const auto& [key, range] : ranges) {
                    if (key != id) continue;
                    out.min = FloatOf(range.first);
                    out.max = FloatOf(range.second);
                }
                return out;
            }

            Ranged Time(std::uint8_t id) const {
                Ranged out;
                if (const auto* bits = Value(id)) out.value = TimeOf(*bits);
                for (const auto& [key, range] : ranges) {
                    if (key != id) continue;
                    out.min = TimeOf(range.first);
                    out.max = TimeOf(range.second);
                }
                return out;
            }
        };

        void ReadGraph(Bytes& in, std::uint32_t points, Curve& curve) {
            curve.points.resize(points);
            for (auto& point : curve.points) {
                point.x = in.F32();
                point.y = in.F32();
                point.shape = in.U32();
            }
        }

        // The curves of the parameters the browser's engine applies; the rest are read past.
        std::vector<Rtpc> ReadRtpcs(Bytes& in) {
            std::vector<Rtpc> kept;
            const std::uint16_t count = in.U16();
            for (std::uint16_t i = 0; i < count && !in.Failed(); ++i) {
                Rtpc rtpc;
                rtpc.parameter = in.U32();
                in.U8(); // Type.
                in.U8(); // Accumulation.
                const std::uint32_t param = in.Var();
                in.U32(); // Curve.
                rtpc.curve.scaling = in.U8();
                ReadGraph(in, in.U16(), rtpc.curve);
                constexpr std::array applied{Param::Volume, Param::Pitch, Param::LowPass, Param::HighPass, Param::BusVolume, Param::MakeUpGain};
                const auto found = std::find_if(applied.begin(), applied.end(), [param](Param kind) { return static_cast<std::uint32_t>(kind) == param; });
                if (found == applied.end()) continue;
                rtpc.param = *found;
                kept.push_back(std::move(rtpc));
            }
            return kept;
        }

        void ReadStateGroups(Bytes& in) {
            const std::uint32_t stateGroups = in.U32();
            for (std::uint32_t i = 0; i < stateGroups && !in.Failed(); ++i) {
                in.U32(); // Group.
                in.U8();  // Synchronization.
                in.Skip(std::size_t{in.U16()} * 8);
            }
        }

        std::vector<std::uint32_t> ReadChildren(Bytes& in) {
            const std::uint32_t count = in.U32();
            std::vector<std::uint32_t> children;
            for (std::uint32_t i = 0; i < count && !in.Failed(); ++i)
                children.push_back(in.U32());
            return children;
        }

        void ReadNodeBase(Bytes& in, bool feedback, Node& node) {
            in.U8(); // Overrides the parent's effects.
            if (const std::uint8_t effects = in.U8()) {
                in.U8(); // Bypassed effects.
                in.Skip(std::size_t{effects} * 7);
            }
            in.U8(); // Overrides the attachment parameters.
            node.bus = in.U32();
            node.parent = in.U32();
            in.U8(); // Priority and MIDI bits.

            Props props;
            props.Read(in);
            node.volume = props.Float(Volume);
            node.pitch = props.Float(Pitch);
            node.lowPass = props.Float(LowPass);
            node.highPass = props.Float(HighPass);
            node.makeUpGain = props.Float(MakeUpGain).value;
            node.initialDelay = props.Time(InitialDelay).value;
            if (const auto* loop = props.Value(Loop)) node.loop = static_cast<std::int32_t>(*loop);

            const std::uint8_t positioning = in.U8();
            node.positioningSet = positioning & 1;
            node.threeD = (positioning >> 3) & 1;
            if (node.positioningSet && node.threeD) {
                const std::uint8_t bits = in.U8();
                node.attenuation = in.U32();
                // Anything but positions the game gives follows a path drawn in Wwise.
                if ((bits & 3) != 1) {
                    in.U8();  // Path mode.
                    in.U32(); // Transition time.
                    in.Skip(std::size_t{in.U32()} * 16);
                    const std::uint32_t items = in.U32();
                    in.Skip(std::size_t{items} * 8);
                    in.Skip(std::size_t{items} * 12);
                }
            }

            if ((in.U8() >> 3) & 1) in.Skip(16); // Auxiliary sends.

            const std::uint8_t limits = in.U8();
            in.U8(); // Virtual voice queue.
            const std::uint16_t instances = in.U16();
            in.U8(); // Below-threshold behaviour.
            in.U8(); // Envelope and loudness bits.
            if ((limits >> 3) & 1) node.maxInstances = instances;

            ReadStateGroups(in);
            node.rtpcs = ReadRtpcs(in);
            if (feedback) in.U32(); // Feedback bus.
        }

        bool ReadSound(Bytes& in, bool feedback, Node& node) {
            node.kind = Kind::Sound;
            const std::uint32_t plugin = in.U32();
            node.streamType = in.U8();
            node.medium = in.U32();
            in.U32(); // In-memory size.
            in.U8();  // Source bits.
            const std::uint32_t pluginType = plugin & 0x0F;
            if (pluginType == 2 || pluginType == 5) in.Skip(in.U32());
            ReadNodeBase(in, feedback, node);
            return in.Done();
        }

        bool ReadRandomSequence(Bytes& in, bool feedback, Node& node) {
            node.kind = Kind::RandomSequence;
            ReadNodeBase(in, feedback, node);
            node.loopCount = in.U16();
            in.U16(); // Loop count modifiers.
            in.U16();
            node.transitionTime = in.F32() / 1000.0f;
            in.F32(); // Transition time modifiers.
            in.F32();
            node.avoidRepeat = in.U16();
            node.transitionMode = in.U8();
            node.randomMode = in.U8();
            node.mode = in.U8();
            const std::uint8_t bits = in.U8();
            node.resetPlaylist = (bits >> 1) & 1;
            node.continuous = (bits >> 3) & 1;
            node.global = (bits >> 4) & 1;
            node.children = ReadChildren(in);
            const std::uint16_t items = in.U16();
            for (std::uint16_t i = 0; i < items && !in.Failed(); ++i) {
                PlaylistItem item;
                item.node = in.U32();
                item.weight = static_cast<std::int32_t>(in.U32());
                node.playlist.push_back(item);
            }
            return in.Done();
        }

        bool ReadSwitch(Bytes& in, bool feedback, Node& node) {
            node.kind = Kind::Switch;
            ReadNodeBase(in, feedback, node);
            node.byState = in.U8() == 1;
            node.switchGroup = in.U32();
            node.defaultState = in.U32();
            in.U8(); // Continuous validation.
            node.children = ReadChildren(in);
            const std::uint32_t cases = in.U32();
            for (std::uint32_t i = 0; i < cases && !in.Failed(); ++i) {
                SwitchCase entry;
                entry.state = in.U32();
                entry.nodes = ReadChildren(in);
                node.cases.push_back(std::move(entry));
            }
            in.Skip(std::size_t{in.U32()} * 14); // Per-child switch behaviour.
            return in.Done();
        }

        bool ReadActorMixer(Bytes& in, bool feedback, Node& node) {
            node.kind = Kind::ActorMixer;
            ReadNodeBase(in, feedback, node);
            node.children = ReadChildren(in);
            return in.Done();
        }

        bool ReadLayer(Bytes& in, bool feedback, Node& node) {
            node.kind = Kind::Layer;
            ReadNodeBase(in, feedback, node);
            node.children = ReadChildren(in);
            const std::uint32_t layers = in.U32();
            for (std::uint32_t i = 0; i < layers && !in.Failed(); ++i) {
                Layer& layer = node.layers.emplace_back();
                in.U32(); // Layer.
                layer.rtpcs = ReadRtpcs(in);
                layer.crossfade = in.U32();
                in.U8(); // Its type.
                const std::uint32_t children = in.U32();
                for (std::uint32_t child = 0; child < children && !in.Failed(); ++child) {
                    auto& [id, curve] = layer.children.emplace_back();
                    id = in.U32();
                    ReadGraph(in, in.U32(), curve);
                }
            }
            in.U8(); // Continuous validation.
            return in.Done();
        }

        bool ReadBus(Bytes& in, bool feedback, Bus& bus) {
            bus.parent = in.U32();
            const std::uint8_t count = in.U8();
            std::vector<std::uint8_t> ids(count);
            for (auto& id : ids)
                id = in.U8();
            for (const auto id : ids) {
                const float value = in.F32();
                if (id == Volume || id == BusVolume) bus.volume += value;
            }

            in.U8(); // Positioning.
            in.U8(); // Limit bits.
            bus.maxInstances = in.U16();
            in.U32(); // Channel configuration.
            in.U8();  // HDR bits.
            in.U32(); // Recovery time.
            in.F32(); // Largest duck.
            const std::uint32_t ducks = in.U32();
            for (std::uint32_t i = 0; i < ducks && !in.Failed(); ++i) {
                Duck& duck = bus.ducks.emplace_back();
                duck.bus = in.U32();
                duck.volume = in.F32();
                duck.fadeOut = static_cast<float>(static_cast<std::int32_t>(in.U32())) / 1000.0f;
                duck.fadeIn = static_cast<float>(static_cast<std::int32_t>(in.U32())) / 1000.0f;
                in.U8(); // Fade curve.
                in.U8(); // Ducked property.
            }
            if (const std::uint8_t effects = in.U8()) {
                in.U8(); // Bypassed effects.
                in.Skip(std::size_t{effects} * 7);
            }
            in.U8();  // Overrides the attachment parameters.
            in.U32(); // Mixer plug-in.
            in.U8();  // Its share set.
            bus.rtpcs = ReadRtpcs(in);
            ReadStateGroups(in);
            if (feedback) in.U32(); // Feedback bus.
            return in.Done();
        }

        // The Init bank's project settings: the volume threshold and the game parameters' start values.
        void ReadSettings(std::span<const std::uint8_t> chunk, Bank& bank) {
            Bytes in(chunk);
            const float threshold = in.F32();
            in.U16(); // Most voices.
            const std::uint32_t stateGroups = in.U32();
            for (std::uint32_t i = 0; i < stateGroups && !in.Failed(); ++i) {
                in.U32(); // Group.
                in.U32(); // Default transition time.
                in.Skip(std::size_t{in.U32()} * 12);
            }
            const std::uint32_t switchGroups = in.U32();
            for (std::uint32_t i = 0; i < switchGroups && !in.Failed(); ++i) {
                in.U32(); // Group.
                in.U32(); // Its game parameter.
                in.U8();  // Its type.
                in.Skip(std::size_t{in.U32()} * 12);
            }
            const std::uint32_t parameters = in.U32();
            std::unordered_map<std::uint32_t, Parameter> read;
            for (std::uint32_t i = 0; i < parameters && !in.Failed(); ++i) {
                const std::uint32_t id = in.U32();
                Parameter& parameter = read[id];
                parameter.value = in.F32();
                in.U32(); // Ramp.
                in.F32(); // Ramp up.
                in.F32(); // Ramp down.
                parameter.builtIn = in.U8();
            }
            if (in.Failed()) return;
            bank.volumeThreshold = threshold;
            bank.parameters = std::move(read);
        }

        bool ReadExceptions(Bytes& in) {
            in.Skip(std::size_t{in.U32()} * 5);
            return !in.Failed();
        }

        bool ReadAction(Bytes& in, Action& action) {
            action.type = in.U16();
            action.target = in.U32();
            in.U8(); // Targets a bus.
            Props props;
            props.Read(in);
            action.delay = props.Time(DelayTime);
            action.fade = props.Time(TransitionTime);

            const auto setValue = [&in, &action](bool specific) {
                in.U8(); // Fade curve.
                if (specific) {
                    action.valueMeaning = in.U8();
                    action.value = in.F32();
                    in.F32();
                    in.F32();
                }
                ReadExceptions(in);
            };

            switch (action.type >> 8) {
                case 0x01: // Stop.
                case 0x22: // Reset playlist.
                    in.U8();
                    ReadExceptions(in);
                    break;
                case 0x02: // Pause.
                case 0x03: // Resume.
                    in.U8();
                    in.U8();
                    ReadExceptions(in);
                    break;
                case 0x04: // Play.
                case 0x05: // Play and continue.
                    in.U8();
                    in.U32(); // Bank.
                    break;
                case 0x06: // Mute and unmute.
                case 0x07:
                    setValue(false);
                    break;
                case 0x08: // Pitch, volume, bus volume and filters.
                case 0x09:
                case 0x0A:
                case 0x0B:
                case 0x0C:
                case 0x0D:
                case 0x0E:
                case 0x0F:
                case 0x20:
                case 0x30:
                    setValue(true);
                    break;
                case 0x12: // Set state.
                case 0x19: // Set switch.
                    action.group = in.U32();
                    action.state = in.U32();
                    break;
                case 0x13: // Game parameters.
                case 0x14:
                    in.U8(); // Fade curve.
                    in.U8(); // Bypasses the transition.
                    action.valueMeaning = in.U8();
                    action.value = in.F32();
                    in.F32();
                    in.F32();
                    ReadExceptions(in);
                    break;
                case 0x1A: // Effect bypass.
                case 0x1B:
                case 0x33:
                case 0x34:
                case 0x35:
                case 0x36:
                case 0x37:
                    in.U8();
                    in.U8();
                    ReadExceptions(in);
                    break;
                case 0x1E: // Seek.
                    in.U8();
                    in.Skip(12);
                    in.U8();
                    ReadExceptions(in);
                    break;
                default: // Use state, events, break, trigger, release, play event: nothing more.
                    break;
            }
            return in.Done();
        }

        bool ReadAttenuation(Bytes& in, Attenuation& attenuation) {
            if (in.U8() & 1) in.Skip(20); // Cone.
            for (auto& use : attenuation.use)
                use = static_cast<std::int8_t>(in.U8());
            const std::uint8_t curves = in.U8();
            attenuation.curves.resize(curves);
            for (auto& curve : attenuation.curves) {
                curve.scaling = in.U8();
                ReadGraph(in, in.U16(), curve);
            }
            ReadRtpcs(in);
            return in.Done();
        }

        // Wwise Meter: its parameter block ends with the game parameter it writes the bus's level to, and holds the
        // lowest level it writes at byte 8.
        void ReadMeter(Bytes& in, std::unordered_map<std::uint32_t, float>& meters) {
            constexpr std::uint32_t MeterPlugin = 0x00810003;
            constexpr std::uint32_t BlockSize = 26;
            const std::uint32_t plugin = in.U32();
            const std::uint32_t size = in.U32();
            if (plugin != MeterPlugin || size != BlockSize) return;
            in.Skip(8);
            const float floor = in.F32();
            in.Skip(10);
            const std::uint32_t parameter = in.U32();
            if (in.Failed() || !parameter) return;
            const auto [at, added] = meters.try_emplace(parameter, floor);
            if (!added) at->second = (std::min)(at->second, floor);
        }

        void ReadHierarchy(std::span<const std::uint8_t> chunk, bool feedback, Bank& bank, std::unordered_map<std::uint32_t, float>& meters) {
            Bytes in(chunk);
            const std::uint32_t count = in.U32();
            for (std::uint32_t i = 0; i < count && !in.Failed(); ++i) {
                const std::uint8_t kind = in.U8();
                const std::uint32_t size = in.U32();
                const std::size_t start = in.At();
                in.Skip(size);
                if (in.Failed() || size < 4) return;

                ++bank.objects;
                Bytes body(chunk.subspan(start + 4, size - 4));
                std::uint32_t id = 0;
                std::memcpy(&id, chunk.data() + start, sizeof(id));

                bool read = true;
                switch (static_cast<Kind>(kind)) {
                    case Kind::Sound:
                        read = ReadSound(body, feedback, bank.nodes[id]);
                        break;
                    case Kind::RandomSequence:
                        read = ReadRandomSequence(body, feedback, bank.nodes[id]);
                        break;
                    case Kind::Switch:
                        read = ReadSwitch(body, feedback, bank.nodes[id]);
                        break;
                    case Kind::ActorMixer:
                        read = ReadActorMixer(body, feedback, bank.nodes[id]);
                        break;
                    case Kind::Layer:
                        read = ReadLayer(body, feedback, bank.nodes[id]);
                        break;
                    case Kind::Action:
                        read = ReadAction(body, bank.actions[id]);
                        break;
                    case Kind::Event: {
                        auto& actions = bank.events[id];
                        const std::uint32_t listed = body.U32();
                        for (std::uint32_t action = 0; action < listed && !body.Failed(); ++action)
                            actions.push_back(body.U32());
                        read = body.Done();
                        break;
                    }
                    case Kind::Attenuation:
                        read = ReadAttenuation(body, bank.attenuations[id]);
                        break;
                    case Kind::Bus:
                    case Kind::AuxiliaryBus:
                        read = ReadBus(body, feedback, bank.buses[id]);
                        break;
                    case Kind::EffectShareSet:
                    case Kind::Effect:
                        ReadMeter(body, meters);
                        break;
                    default:
                        break;
                }
                if (read) continue;

                ++bank.unread;
                bank.nodes.erase(id);
                bank.actions.erase(id);
                bank.events.erase(id);
                bank.attenuations.erase(id);
                bank.buses.erase(id);
            }
        }

        bool ReadAt(std::ifstream& file, std::uint64_t at, void* to, std::size_t bytes) {
            file.clear();
            file.seekg(static_cast<std::streamoff>(at));
            return file.read(static_cast<char*>(to), static_cast<std::streamsize>(bytes)) && file.gcount() == static_cast<std::streamsize>(bytes);
        }

        struct FileEntry {
            std::uint32_t id;
            std::uint32_t blockSize;
            std::uint32_t size;
            std::uint32_t startBlock;
            std::uint32_t language;
        };

        static_assert(sizeof(FileEntry) == 20);

        std::optional<Bank> ReadBank(std::ifstream& file, const FileEntry& entry) {
            const std::uint64_t start = std::uint64_t{entry.startBlock} * entry.blockSize;
            if (entry.size > LargestBank) return std::nullopt;
            std::vector<std::uint8_t> bytes(entry.size);
            if (!ReadAt(file, start, bytes.data(), bytes.size())) return std::nullopt;

            Bank bank;
            bank.id = entry.id;
            std::unordered_map<std::uint32_t, float> meters;
            bool feedback = false;
            std::span<const std::uint8_t> index;
            std::uint64_t dataAt = 0;
            for (std::size_t at = 0; at + 8 <= bytes.size();) {
                char tag[4]{};
                std::uint32_t size = 0;
                std::memcpy(tag, bytes.data() + at, 4);
                std::memcpy(&size, bytes.data() + at + 4, 4);
                at += 8;
                if (size > bytes.size() - at) break;
                const std::span<const std::uint8_t> chunk(bytes.data() + at, size);
                if (std::memcmp(tag, "BKHD", 4) == 0) {
                    std::uint32_t version = 0;
                    std::uint32_t flags = 0;
                    if (size < 16) return std::nullopt;
                    std::memcpy(&version, chunk.data(), 4);
                    std::memcpy(&flags, chunk.data() + 12, 4);
                    if (version != BankVersion) return std::nullopt;
                    feedback = flags & 1;
                } else if (std::memcmp(tag, "DIDX", 4) == 0) {
                    index = chunk;
                } else if (std::memcmp(tag, "DATA", 4) == 0) {
                    dataAt = start + at;
                } else if (std::memcmp(tag, "HIRC", 4) == 0) {
                    ReadHierarchy(chunk, feedback, bank, meters);
                } else if (std::memcmp(tag, "STMG", 4) == 0) {
                    ReadSettings(chunk, bank);
                }
                at += size;
            }
            for (const auto& [id, floor] : meters) {
                if (const auto parameter = bank.parameters.find(id); parameter != bank.parameters.end()) parameter->second.value = floor;
            }

            for (std::size_t at = 0; dataAt && at + 12 <= index.size(); at += 12) {
                std::uint32_t id = 0;
                std::uint32_t offset = 0;
                std::uint32_t size = 0;
                std::memcpy(&id, index.data() + at, 4);
                std::memcpy(&offset, index.data() + at + 4, 4);
                std::memcpy(&size, index.data() + at + 8, 4);
                bank.media[id] = {dataAt + offset, size};
            }
            return bank;
        }

        float Shape(std::uint32_t shape, float t) {
            constexpr float Pi = std::numbers::pi_v<float>;
            switch (shape) {
                case 0: // Log3.
                    return 1.0f - std::pow(1.0f - t, 3.0f);
                case 1: // Sine.
                    return std::sin(t * Pi * 0.5f);
                case 2: // Log1.
                    return 1.0f - std::pow(1.0f - t, 1.41f);
                case 3: // Inverted S.
                    return 0.5f + std::asin(std::clamp(2.0f * t - 1.0f, -1.0f, 1.0f)) / Pi;
                case 5: // S.
                    return (1.0f - std::cos(t * Pi)) * 0.5f;
                case 6: // Exp1.
                    return std::pow(t, 1.41f);
                case 7: // Reciprocal sine.
                    return 1.0f - std::cos(t * Pi * 0.5f);
                case 8: // Exp3.
                    return t * t * t;
                case 9: // Constant.
                    return 0.0f;
                default:
                    return t;
            }
        }

    } // namespace

    float Curve::Stored(float x) const {
        if (points.empty()) return 0.0f;
        if (x <= points.front().x) return points.front().y;
        if (x >= points.back().x) return points.back().y;
        const auto after = std::upper_bound(points.begin(), points.end(), x, [](float value, const CurvePoint& point) { return value < point.x; });
        const auto& left = *(after - 1);
        const auto& right = *after;
        const float span = right.x - left.x;
        const float t = span > 0.0f ? (x - left.x) / span : 1.0f;
        return left.y + (right.y - left.y) * Shape(left.shape, t);
    }

    float Curve::At(float x) const {
        const float stored = Stored(x);
        constexpr std::uint8_t DecibelScaling = 2;
        if (scaling != DecibelScaling) return stored;

        const float gain = 1.0f - std::abs(stored);
        const float db = gain > 0.0f ? (std::max)(20.0f * std::log10(gain), Silent) : Silent;
        return stored < 0.0f ? db : -db;
    }

    float Attenuation::MaxDistance() const {
        const std::int8_t dry = use[0];
        if (dry < 0 || static_cast<std::size_t>(dry) >= curves.size() || curves[dry].points.empty()) return 0.0f;
        return curves[dry].points.back().x;
    }

    std::optional<Package> ReadPackage(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        char magic[4]{};
        std::uint32_t headerSize = 0;
        if (!ReadAt(file, 0, magic, 4) || std::memcmp(magic, "AKPK", 4) != 0 || !ReadAt(file, 4, &headerSize, 4) || headerSize > LargestTables) return std::nullopt;

        std::vector<std::uint8_t> tables(headerSize);
        if (!ReadAt(file, 8, tables.data(), tables.size())) return std::nullopt;
        Bytes header(tables);
        header.U32(); // Version.
        const std::uint32_t languages = header.U32();
        const std::uint32_t bankTable = header.U32();
        const std::uint32_t streamTable = header.U32();
        // Packagers from 2016 on add a fourth size, for the external sources.
        std::uint32_t externalTable = 0;
        std::memcpy(&externalTable, tables.data() + (std::min<std::size_t>)(16, tables.size() - 4), 4);
        const bool fourTables = tables.size() >= 20 && std::uint64_t{20} + languages + bankTable + streamTable + externalTable == headerSize;
        const std::size_t bankAt = (fourTables ? 20 : 16) + std::size_t{languages};
        const std::size_t streamAt = bankAt + bankTable;

        const auto entries = [&tables](std::size_t at, std::uint32_t tableSize) {
            std::vector<FileEntry> list;
            std::uint32_t count = 0;
            if (at + 4 > tables.size()) return list;
            std::memcpy(&count, tables.data() + at, 4);
            if (std::uint64_t{count} * sizeof(FileEntry) + 4 > tableSize || at + 4 + std::size_t{count} * sizeof(FileEntry) > tables.size()) return list;
            list.resize(count);
            std::memcpy(list.data(), tables.data() + at + 4, list.size() * sizeof(FileEntry));
            return list;
        };

        Package package;
        for (const auto& entry : entries(bankAt, bankTable)) {
            if (auto bank = ReadBank(file, entry)) package.banks.push_back(std::move(*bank));
        }
        for (const auto& entry : entries(streamAt, streamTable))
            package.streamed[entry.id] = {std::uint64_t{entry.startBlock} * entry.blockSize, entry.size};
        return package;
    }

} // namespace MatchLedger::WwiseBank
