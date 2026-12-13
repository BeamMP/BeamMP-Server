// BeamMP, the BeamNG.drive multiplayer mod.
// Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
//
// BeamMP Ltd. can be contacted by electronic mail via contact@beammp.com.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published
// by the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "TServer.h"
#include "Client.h"
#include "Common.h"
#include "CustomAssert.h"
#include "TLuaEngine.h"
#include "TNetwork.h"
#include "TPPSMonitor.h"
#include <TLuaPlugin.h>
#include <algorithm>
#include <any>
#include <optional>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include <BeamMP/Packets.h>

#include "LuaAPI.h"

#undef GetObject // Fixes Windows

#include "Json.h"

[[maybe_unused]] static std::optional<std::pair<int, int>> GetPidVid(const std::string& str) {
    auto IDSep = str.find('-');
    std::string pid = str.substr(0, IDSep);
    std::string vid = str.substr(IDSep + 1);

    if (pid.find_first_not_of("0123456789") == std::string::npos && vid.find_first_not_of("0123456789") == std::string::npos) {
        try {
            int PID = stoi(pid);
            int VID = stoi(vid);
            return { { PID, VID } };
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}
TEST_CASE("GetPidVid") {
    SUBCASE("Valid singledigit") {
        const auto MaybePidVid = GetPidVid("0-1");
        CHECK(MaybePidVid);
        auto [pid, vid] = MaybePidVid.value();

        CHECK_EQ(pid, 0);
        CHECK_EQ(vid, 1);
    }
    SUBCASE("Valid doubledigit") {
        const auto MaybePidVid = GetPidVid("10-12");
        CHECK(MaybePidVid);
        auto [pid, vid] = MaybePidVid.value();

        CHECK_EQ(pid, 10);
        CHECK_EQ(vid, 12);
    }
    SUBCASE("Valid doubledigit 2") {
        const auto MaybePidVid = GetPidVid("10-2");
        CHECK(MaybePidVid);
        auto [pid, vid] = MaybePidVid.value();

        CHECK_EQ(pid, 10);
        CHECK_EQ(vid, 2);
    }
    SUBCASE("Valid doubledigit 3") {
        const auto MaybePidVid = GetPidVid("33-23");
        CHECK(MaybePidVid);
        auto [pid, vid] = MaybePidVid.value();

        CHECK_EQ(pid, 33);
        CHECK_EQ(vid, 23);
    }
    SUBCASE("Valid doubledigit 4") {
        const auto MaybePidVid = GetPidVid("3-23");
        CHECK(MaybePidVid);
        auto [pid, vid] = MaybePidVid.value();

        CHECK_EQ(pid, 3);
        CHECK_EQ(vid, 23);
    }
    SUBCASE("Empty string") {
        const auto MaybePidVid = GetPidVid("");
        CHECK(!MaybePidVid);
    }
    SUBCASE("Invalid separator") {
        const auto MaybePidVid = GetPidVid("0x0");
        CHECK(!MaybePidVid);
    }
    SUBCASE("Missing pid") {
        const auto MaybePidVid = GetPidVid("-0");
        CHECK(!MaybePidVid);
    }
    SUBCASE("Missing vid") {
        const auto MaybePidVid = GetPidVid("0-");
        CHECK(!MaybePidVid);
    }
    SUBCASE("Invalid pid") {
        const auto MaybePidVid = GetPidVid("x-0");
        CHECK(!MaybePidVid);
    }
    SUBCASE("Invalid vid") {
        const auto MaybePidVid = GetPidVid("0-x");
        CHECK(!MaybePidVid);
    }
}
TServer::TServer(const std::vector<std::string_view>& Arguments) {
    beammp_info("BeamMP Server v" + Application::ServerVersionString());
    Application::SetSubsystemStatus("Server", Application::Status::Starting);
    std::mt19937_64 TimeSyncRandomDevice(std::random_device{}());

    TimeSyncStart = std::chrono::steady_clock::now()
        - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(std::uniform_real_distribution<double>(0.0, 2592000.0)(TimeSyncRandomDevice))
        );
    Application::SetSubsystemStatus("Server", Application::Status::Good);
}

void TServer::RemoveClient(const std::weak_ptr<TClient>& WeakClientPtr) {
    auto LockedClientPtr = WeakClientPtr.lock();
    if (!LockedClientPtr) {
        return;
    }
    TClient& Client = *LockedClientPtr;
    beammp_debug("removing client " + Client.GetName() + " (" + std::to_string(ClientCount()) + ")");
    Client.ClearCars();
    WriteLock Lock(mClientsMutex);
    mClients.erase(LockedClientPtr);
}

void TServer::ForEachClient(const std::function<bool(std::weak_ptr<TClient>)>& Fn) {
    decltype(mClients) Clients;
    {
        ReadLock lock(mClientsMutex);
        Clients = mClients;
    }
    for (auto& Client : Clients) {
        if (!Fn(Client)) {
            break;
        }
    }
}

size_t TServer::ClientCount() const {
    ReadLock Lock(mClientsMutex);
    return mClients.size();
}

// A vehicle packet is only accepted from the vehicle's owner. Mirrors the old
// GetPidVid() checks: both IDs must be non-negative and the PID must be the
// sender's own ID.
static bool IsOwnVehicle(const TClient& c, const BeamMP::VehicleId& Id) {
    return Id.pid >= 0 && Id.vid >= 0 && Id.pid == c.GetID();
}

static bool AnyResultNonZero(const std::vector<std::shared_ptr<TLuaResult>>& Futures) {
    return std::any_of(Futures.begin(), Futures.end(),
        [](const std::shared_ptr<TLuaResult>& Result) {
            auto Snapshot = Result->GetDetachedSnapshot();
            if (Snapshot.Error) {
                return false;
            }
            const int* MaybeInt = std::get_if<int>(&Snapshot.Result.V);
            if (MaybeInt == nullptr) {
                return false;
            }
            return *MaybeInt != 0;
        });
}

void TServer::GlobalParser(const std::weak_ptr<TClient>& Client, const BeamMP::Packet& Packet, TPPSMonitor& PPSMonitor, TNetwork& Network, bool udp) {
    auto LockedClient = Client.lock();
    if (!LockedClient) {
        return;
    }

    // packets that are only valid over TCP (legacy 'H', 'O', 'C', 'E', 't')
    const auto RejectUDP = [&]() {
        if (udp) {
            beammp_debugf("Received {} packet over UDP from client '{}' ({}), ignoring it", Packet.name(), LockedClient->GetName(), LockedClient->GetID());
        }
        return udp;
    };

    // legacy V, W, X, Y
    if (const auto* State = dynamic_cast<const BeamMP::VehicleStatePacket*>(&Packet)) {
        if (!IsOwnVehicle(*LockedClient, State->id())) {
            return;
        }
        PPSMonitor.IncrementInternalPPS();
        Network.SendToAll(LockedClient.get(), *State, false, false);
        return;
    }

    // legacy 'Zp'
    if (const auto* Position = dynamic_cast<const BeamMP::VehiclePositionPacket*>(&Packet)) {
        PPSMonitor.IncrementInternalPPS();
        if (!IsOwnVehicle(*LockedClient, Position->id())) {
            return;
        }
        Network.SendToAll(LockedClient.get(), *Position, false, false);
        HandlePosition(*LockedClient, *Position);
        return;
    }

    // legacy 't'
    if (const auto* TimeSync = dynamic_cast<const BeamMP::TimeSyncRequestPacket*>(&Packet)) {
        if (udp) {
            return;
        }
        const uint64_t Time = GetServerTimeMS();
        LockedClient->SetSelfPing(TimeSync->selfPing());
        beammp_debugf("Sending server time {} to client  '{}' ({}), client time: {}", Time, LockedClient->GetName(), LockedClient->GetID(), TimeSync->clientTime());
        if (!Network.Respond(*LockedClient, BeamMP::TimeSyncResponsePacket(TimeSync->clientTime(), Time), true)) {
            Network.DisconnectClient(*LockedClient, "Failed to send time");
        }
        return;
    }

    // legacy 'H', initial connection
    if (dynamic_cast<const BeamMP::ClientReadyPacket*>(&Packet)) {
        if (RejectUDP()) {
            return;
        }
        if (!Network.SyncClient(Client)) {
            // TODO handle
        }
        return;
    }

    // legacy 'p'
    if (dynamic_cast<const BeamMP::PingPacket*>(&Packet)) {
        if (!Network.Respond(*LockedClient, BeamMP::PingPacket(), false)) {
            // failed to send
            Network.DisconnectClient(*LockedClient, "Failed to send ping");
        } else {
            Network.UpdatePlayer(*LockedClient);
        }
        return;
    }

    // legacy 'C'
    if (const auto* Chat = dynamic_cast<const BeamMP::ChatMessagePacket*>(&Packet)) {
        if (RejectUDP()) {
            return;
        }
        const std::string& Message = Chat->message();
        if (Message.empty()) {
            beammp_debugf("Empty chat message received from '{}' ({}), ignoring it", LockedClient->GetName(), LockedClient->GetID());
            return;
        }
        if (Message.size() > 500) {
            beammp_debugf("Chat message too long from '{}' ({}), ignoring it", LockedClient->GetName(), LockedClient->GetID());
            return;
        }
        auto Futures = LuaAPI::MP::Engine->TriggerEvent("onChatMessage", "", LockedClient->GetID(), LockedClient->GetName(), Message);
        TLuaEngine::WaitForAll(Futures);
        // the old log line contained everything after "C:<name>:", i.e. a leading space
        LogChatMessage(LockedClient->GetName(), LockedClient->GetID(), " " + Message);
        bool Rejected = AnyResultNonZero(Futures);
        if (!Rejected) {
            Network.SendToAll(nullptr, BeamMP::ChatMessagePacket(LockedClient->GetName(), Message), true, true);
        }
        auto PostFutures = LuaAPI::MP::Engine->TriggerEvent("postChatMessage", "", !Rejected, LockedClient->GetID(), LockedClient->GetName(), Message);
        LuaAPI::MP::Engine->ReportErrors(PostFutures);
        return;
    }

    // legacy 'E'
    if (const auto* Event = dynamic_cast<const BeamMP::EventPacket*>(&Packet)) {
        if (RejectUDP()) {
            return;
        }
        HandleEvent(*LockedClient, Event->eventName(), Event->data());
        return;
    }

    // legacy 'N'
    if (const auto* Nametag = dynamic_cast<const BeamMP::NametagPacket*>(&Packet)) {
        Network.SendToAll(LockedClient.get(), *Nametag, false, true);
        return;
    }

    // legacy 'O'
    if (IsVehicleLifecyclePacket(Packet)) {
        if (RejectUDP()) {
            return;
        }
        ParseVehicle(*LockedClient, Packet, Network);
        return;
    }

    beammp_tracef("Ignoring unexpected {} packet from client {}", Packet.name(), LockedClient->GetID());
}

bool TServer::IsVehicleLifecyclePacket(const BeamMP::Packet& Packet) {
    const auto Code = Packet.code();
    return Code >= BeamMP::VehicleSpawnRequestPacket::m_code && Code <= BeamMP::VehicleSwitchPacket::m_code;
}

void TServer::HandleEvent(TClient& c, const std::string& Name, const std::string& Data) {
    static const std::vector<std::string> exclude = { "onInit", "onFileChanged", "onVehicleDeleted", "onConsoleInput", "onPlayerAuth", "postPlayerAuth", "onPlayerDisconnect",
        "onPlayerConnecting", "onPlayerJoining", "onPlayerJoin", "onChatMessage", "postChatMessage", "onVehicleSpawn", "postVehicleSpawn", "onVehicleEdited", "postVehicleEdited",
        "onVehicleReset", "onVehiclePaintChanged", "onShutdown" };

    if (std::ranges::find(exclude, Name) != exclude.end()) {
        beammp_debugf("Excluded event triggered by client '{}' ({}): '{}', ignoring.", c.GetName(), c.GetID(), Name);
        return;
    }
    LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent(Name, "", c.GetID(), Data));
}

bool TServer::IsUnicycle(TClient& c, const std::string& CarJson) {
    try {
        auto Car = nlohmann::json::parse(CarJson);
        const std::string jbm = "jbm";
        if (Car.contains(jbm) && Car[jbm].is_string() && Car[jbm] == "unicycle") {
            return true;
        }
    } catch (const std::exception& e) {
        beammp_warn("Failed to parse vehicle data as json for client " + std::to_string(c.GetID()) + ": '" + CarJson + "'.");
    }
    return false;
}

bool TServer::ShouldSpawn(TClient& c, const std::string& CarJson, int ID) {
    if (IsUnicycle(c, CarJson) && c.GetUnicycleID() < 0) {
        c.SetUnicycleID(ID);
        return true;
    } else {
        return c.GetCarCount() < Application::Settings.getAsInt(Settings::Key::General_MaxCars);
    }
}

void TServer::ParseVehicle(TClient& c, const BeamMP::Packet& Packet, TNetwork& Network) {
    // Lua events receive exactly what they used to: the legacy packet text
    // without its "Ox:" prefix.
    const auto LuaBody = [](const BeamMP::Packet& P) { return P.toLegacy().substr(3); };

    if (const auto* Spawn = dynamic_cast<const BeamMP::VehicleSpawnRequestPacket*>(&Packet)) {
        beammp_tracef("got {}", PacketToString(Packet));
        int CarID = c.GetOpenCarID();
        beammp_debugf("'{}' created a car with ID {}", c.GetName(), CarID);

        const std::string& CarJson = Spawn->json();
        const BeamMP::VehicleSpawnedPacket Spawned(c.GetRoles(), c.GetName(), { c.GetID(), CarID }, CarJson);
        auto Futures = LuaAPI::MP::Engine->TriggerEvent("onVehicleSpawn", "", c.GetID(), CarID, LuaBody(Spawned));
        TLuaEngine::WaitForAll(Futures);
        bool ShouldntSpawn = AnyResultNonZero(Futures);

        bool SpawnConfirmed = false;
        auto CarJsonDoc = nlohmann::json::parse(CarJson, nullptr, false);
        if (ShouldSpawn(c, CarJson, CarID) && !ShouldntSpawn && !CarJsonDoc.is_discarded()) {
            c.AddNewCar(CarID, CarJsonDoc);
            Network.SendToAll(nullptr, Spawned, true, true);
            SpawnConfirmed = true;
        } else {
            if (!Network.Respond(c, Spawned, true)) {
                // TODO: handle
            }
            LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onVehicleDeleted", "", c.GetID(), CarID));
            if (!Network.Respond(c, BeamMP::VehicleDeletePacket({ c.GetID(), CarID }), true)) {
                // TODO: handle
            }
            beammp_debugf("{} (force : car limit/lua) removed ID {}", c.GetName(), CarID);
            SpawnConfirmed = false;
        }
        auto PostFutures = LuaAPI::MP::Engine->TriggerEvent("postVehicleSpawn", "", SpawnConfirmed, c.GetID(), CarID, LuaBody(Spawned));
        // the post event is not cancellable so we dont wait for it
        LuaAPI::MP::Engine->ReportErrors(PostFutures);
        return;
    }

    if (const auto* Edit = dynamic_cast<const BeamMP::VehicleEditPacket*>(&Packet)) {
        beammp_tracef("got {}", PacketToString(Packet));
        if (!IsOwnVehicle(c, Edit->id())) {
            return;
        }
        const int VID = Edit->vid();
        auto Futures = LuaAPI::MP::Engine->TriggerEvent("onVehicleEdited", "", c.GetID(), VID, LuaBody(*Edit));
        TLuaEngine::WaitForAll(Futures);
        bool ShouldntAllow = AnyResultNonZero(Futures);

        auto FoundPos = Edit->data().find('{');
        FoundPos = FoundPos == std::string::npos ? 0 : FoundPos; // attempt at sanitizing this
        bool Allowed = false;
        if ((c.GetUnicycleID() != VID || IsUnicycle(c, Edit->data().substr(FoundPos)))
            && !ShouldntAllow) {
            Network.SendToAll(&c, *Edit, false, true);
            Apply(c, VID, Edit->data());
            Allowed = true;
        } else {
            if (c.GetUnicycleID() == VID) {
                c.SetUnicycleID(-1);
            }
            Network.SendToAll(nullptr, BeamMP::VehicleDeletePacket({ c.GetID(), VID }), true, true);
            LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onVehicleDeleted", "", c.GetID(), VID));
            c.DeleteCar(VID);
            Allowed = false;
        }

        auto PostFutures = LuaAPI::MP::Engine->TriggerEvent("postVehicleEdited", "", Allowed, c.GetID(), VID, LuaBody(*Edit));
        // the post event is not cancellable so we dont wait for it
        LuaAPI::MP::Engine->ReportErrors(PostFutures);
        return;
    }

    if (const auto* Delete = dynamic_cast<const BeamMP::VehicleDeletePacket*>(&Packet)) {
        beammp_tracef("got {}", PacketToString(Packet));
        if (!IsOwnVehicle(c, Delete->id())) {
            return;
        }
        const int VID = Delete->vid();
        if (c.GetUnicycleID() == VID) {
            c.SetUnicycleID(-1);
        }
        Network.SendToAll(nullptr, *Delete, true, true);
        // TODO: should this trigger on all vehicle deletions?
        LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onVehicleDeleted", "", c.GetID(), VID));
        c.DeleteCar(VID);
        beammp_debug(c.GetName() + (" deleted car with ID ") + std::to_string(VID));
        return;
    }

    if (const auto* Reset = dynamic_cast<const BeamMP::VehicleResetPacket*>(&Packet)) {
        beammp_tracef("got {}", PacketToString(Packet));
        if (!IsOwnVehicle(c, Reset->id())) {
            return;
        }
        auto BracketPos = Reset->data().find('{');
        if (BracketPos == std::string::npos) {
            beammp_debugf("Invalid 'Or' packet body from client {}", c.GetID());
            return;
        }
        LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onVehicleReset", "", c.GetID(), Reset->vid(), Reset->data().substr(BracketPos)));
        Network.SendToAll(&c, *Reset, false, true);
        return;
    }

    if (const auto* Beamstate = dynamic_cast<const BeamMP::VehicleBeamstatePacket*>(&Packet)) {
        beammp_tracef("got {}", PacketToString(Packet));
        if (IsOwnVehicle(c, Beamstate->id())) {
            Network.SendToAll(&c, *Beamstate, false, true);
        }
        return;
    }

    if (const auto* Switch = dynamic_cast<const BeamMP::VehicleSwitchPacket*>(&Packet)) {
        Network.SendToAll(&c, *Switch, false, true);
        return;
    }

    if (const auto* Paint = dynamic_cast<const BeamMP::VehiclePaintPacket*>(&Packet)) {
        beammp_tracef("got {}", PacketToString(Packet));
        if (!IsOwnVehicle(c, Paint->id())) {
            return;
        }
        const int VID = Paint->vid();
        auto BracketPos = Paint->data().find('[');
        if (BracketPos == std::string::npos) {
            beammp_debugf("Invalid 'Op' packet body from client {}", c.GetID());
            return;
        }
        const std::string Data = Paint->data().substr(BracketPos);

        LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onVehiclePaintChanged", "", c.GetID(), VID, Data));
        Network.SendToAll(&c, *Paint, false, true);

        auto CarData = c.GetCarData(VID);
        if (CarData == nlohmann::detail::value_t::null)
            return;

        if (CarData.contains("vcf") && CarData.at("vcf").is_object())
            if (CarData.at("vcf").contains("paints") && CarData.at("vcf").at("paints").is_array()) {
                CarData.at("vcf")["paints"] = nlohmann::json::parse(Data);
                c.SetCarData(VID, CarData);
            }
        return;
    }

    beammp_tracef("possibly not implemented: {}", PacketToString(Packet));
}

void TServer::Apply(TClient& c, int VID, const std::string& pckt) {
    auto FoundPos = pckt.find('{');
    if (FoundPos == std::string::npos) {
        beammp_error("Malformed packet received, no '{' found");
        return;
    }

    std::string Packet = pckt.substr(FoundPos);
    nlohmann::json VD = c.GetCarData(VID);
    if (VD == nlohmann::detail::value_t::null) {
        beammp_error("Tried to apply change to vehicle that does not exist");
        return;
    }

    nlohmann::json Pack = nlohmann::json::parse(Packet, nullptr, false);

    if (Pack.is_discarded()) {
        beammp_error("Could not get active vehicle config!");
        return;
    }

    c.SetCarData(VID, Pack);
}

void TServer::InsertClient(const std::shared_ptr<TClient>& NewClient) {
    beammp_debug("inserting client (" + std::to_string(ClientCount()) + ")");
    WriteLock Lock(mClientsMutex); // TODO why is there 30+ threads locked here
    (void)mClients.insert(NewClient);
}

void TServer::HandlePosition(TClient& c, const BeamMP::VehiclePositionPacket& Packet) {
    // the stored position starts at the JSON object, as before
    const auto DataBeginPos = Packet.data().find('{');
    if (DataBeginPos == std::string::npos) {
        return;
    }
    c.SetCarPosition(Packet.vid(), Packet.data().substr(DataBeginPos));
}
