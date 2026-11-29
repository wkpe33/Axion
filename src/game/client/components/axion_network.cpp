#include "axion_network.h"

#include <base/hash.h>
#include <base/log.h>
#include <base/net.h>
#include <base/secure.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/client.h>
#include <engine/image.h>
#include <engine/serverbrowser.h>
#include <engine/shared/axion_cursor.h>
#include <engine/shared/config.h>
#include <engine/shared/json.h>
#include <engine/shared/jsonwriter.h>
#include <engine/storage.h>

#include <game/client/axion_ui.h>
#include <game/client/gameclient.h>
#include <game/localization.h>
#include <game/version.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>

#if !defined(__EMSCRIPTEN__)
extern "C" {
void *axion_ws_open(const char *pUrl, const char *pPath, const char *pSeed, int *pError);
int axion_ws_read(void *pSocket, unsigned char *pBuffer, size_t Size);
bool axion_ws_send(void *pSocket, const char *pBuffer, size_t Size);
void axion_ws_close(void *pSocket);
}
#endif

namespace
{
	using namespace std::chrono_literals;

	void Field(CJsonStringWriter &Writer, const char *pKey, const char *pText)
	{
		Writer.WriteAttribute(pKey);
		Writer.WriteStrValue(pText);
	}

	void Field(CJsonStringWriter &Writer, const char *pKey, int Value)
	{
		Writer.WriteAttribute(pKey);
		Writer.WriteIntValue(Value);
	}

	CJsonStringWriter Message(const char *pType)
	{
		CJsonStringWriter Writer;
		Writer.BeginObject();
		Field(Writer, "v", 1);
		Field(Writer, "type", pType);
		return Writer;
	}

	std::string Finish(CJsonStringWriter &Writer)
	{
		Writer.EndObject();
		return Writer.GetOutputString();
	}

	bool IsId(const std::string &Value)
	{
		return Value.size() == 32 && Value.find_first_not_of("0123456789abcdef") == std::string::npos;
	}

	bool ValidText(const std::string &Value, size_t Max, bool Empty = false)
	{
		if((!Empty && Value.empty()) || Value.size() > Max || !str_utf8_check(Value.c_str()))
			return false;
		const char *pText = Value.c_str();
		while(*pText)
		{
			const int Cp = str_utf8_decode(&pText);
			if(Cp < 32 || (Cp >= 127 && Cp <= 159) || Cp == 0x61c || Cp == 0x200e || Cp == 0x200f ||
				(Cp >= 0x202a && Cp <= 0x202e) || (Cp >= 0x2066 && Cp <= 0x2069))
				return false;
		}
		return true;
	}

	std::string ReadString(const json_value *pObject, const char *pKey)
	{
		const auto *pValue = json_object_get(pObject, pKey);
		if(pValue->type != json_string)
			return {};
		std::string Value(pValue->u.string.ptr, pValue->u.string.length);
		return Value.find('\0') == std::string::npos ? Value : std::string();
	}

	int ReadInt(const json_value *pObject, const char *pKey, int Default = -1)
	{
		const auto *pValue = json_object_get(pObject, pKey);
		if(pValue->type != json_integer || pValue->u.integer < 0 || pValue->u.integer > 100000)
			return Default;
		return static_cast<int>(pValue->u.integer);
	}

	std::string NumericGameEndpoint(const char *pValue)
	{
		NETADDR Addr;
		if(net_addr_from_str(&Addr, pValue) != 0 || Addr.port == 0)
			return {};
		if(Addr.type == NETTYPE_IPV6)
		{
			const NETADDR Mapped = Addr;
			if(std::all_of(Mapped.ip, Mapped.ip + 10, [](unsigned char Byte) { return Byte == 0; }) &&
				Mapped.ip[10] == 255 && Mapped.ip[11] == 255)
			{
				Addr.type = NETTYPE_IPV4;
				std::copy(Mapped.ip + 12, Mapped.ip + 16, Addr.ip);
			}
		}
		if(Addr.type == NETTYPE_IPV4)
		{
			const auto *p = Addr.ip;
			if(p[0] == 0 || p[0] == 10 || p[0] == 127 || p[0] >= 224 ||
				(p[0] == 100 && p[1] >= 64 && p[1] <= 127) || (p[0] == 169 && p[1] == 254) ||
				(p[0] == 172 && p[1] >= 16 && p[1] <= 31) || (p[0] == 192 && (p[1] == 168 || (p[1] == 0 && p[2] == 0))) ||
				(p[0] == 198 && (p[1] == 18 || p[1] == 19)))
				return {};
		}
		else if(Addr.type == NETTYPE_IPV6)
		{
			if((Addr.ip[0] & 0xe0) != 0x20)
				return {};
		}
		else
			return {};
		char aAddress[NETADDR_MAXSTRSIZE];
		net_addr_str(&Addr, aAddress, sizeof(aAddress), true);
		return aAddress;
	}

	std::set<std::string> Ids(const char *pConfig)
	{
		std::set<std::string> Result;
		std::string Values(pConfig);
		for(size_t Pos = 0; Pos < Values.size(); Pos += 33)
		{
			std::string Id = Values.substr(Pos, 32);
			if(IsId(Id) && (Pos + 32 == Values.size() || Values[Pos + 32] == ','))
				Result.insert(Id);
		}
		return Result;
	}

	template<size_t Size>
	void Toggle(char (&aConfig)[Size], const std::string &Id)
	{
		if(!IsId(Id))
			return;
		auto Values = Ids(aConfig);
		if(!Values.erase(Id) && Values.size() < (Size - 1) / 33)
			Values.insert(Id);
		std::string Result;
		for(const auto &Value : Values)
		{
			if(!Result.empty())
				Result += ',';
			Result += Value;
		}
		str_copy(aConfig, Result.c_str());
	}
} // namespace

void CAxionNetwork::OnInit()
{
	CImageInfo Image;
	if(Graphics()->LoadPng(Image, "axion/network_badge.png", IStorage::TYPE_ALL))
	{
		m_BadgeAspect = static_cast<float>(Image.m_Width) / static_cast<float>(Image.m_Height);
		m_Badge = Graphics()->LoadTextureRawMove(Image, 0, "axion/network_badge.png");
	}
}

void CAxionNetwork::OnStateChange(int NewState, int OldState)
{
	if(OldState == IClient::STATE_ONLINE && NewState != IClient::STATE_ONLINE)
	{
		m_Server.clear();
		m_Room.clear();
		m_aBadgeNames.fill(std::string());
		m_NextStatus = 0;
	}
}

void CAxionNetwork::OnShutdown()
{
	StopWorker();
	Graphics()->UnloadTexture(&m_Badge);
}

void CAxionNetwork::StopWorker()
{
	if(!m_Thread.joinable())
		return;
	m_Stop = true;
	m_Wakeup.notify_all();
	m_Thread.join();
}

void CAxionNetwork::Run(std::string Url, std::string CredentialPath)
{
#if !defined(__EMSCRIPTEN__)
	SHA256_DIGEST Random;
	secure_random_fill(Random.data, sizeof(Random.data));
	char aSeed[65];
	sha256_str(Random, aSeed, sizeof(aSeed));
	int Delay = 1;
	int LastError = 0;
	while(!m_Stop)
	{
		int Error = 0;
		std::unique_ptr<void, decltype(&axion_ws_close)> pSocket(axion_ws_open(Url.c_str(), CredentialPath.c_str(), aSeed, &Error), axion_ws_close);
		if(Error && Error != LastError)
			log_info("axion", "WebSocket connection failed (stage %d)", Error);
		LastError = Error;
		if(pSocket)
		{
			m_Transport = true;
			std::string LastStatus;
			auto LastInput = std::chrono::steady_clock::now();
			auto NextHeartbeat = LastInput + 12s;
			const auto Heartbeat = [] { auto Writer = Message("heartbeat"); return Finish(Writer); }();
			const auto Send = [&](const std::string &Data) { return axion_ws_send(pSocket.get(), Data.data(), Data.size()); };
			while(!m_Stop)
			{
				std::string Status;
				std::deque<std::string> Pending;
				{
					const std::lock_guard Lock(m_Mutex);
					Status = m_StatusPayload;
					Pending.swap(m_Outbox);
				}
				if(!Status.empty() && Status != LastStatus)
				{
					if(!Send(Status))
						break;
					LastStatus = std::move(Status);
				}
				if(std::any_of(Pending.begin(), Pending.end(), [&](const auto &Payload) { return !Send(Payload); }))
					break;
				const auto Now = std::chrono::steady_clock::now();
				if(Now - LastInput > 42s)
					break;
				if(Now >= NextHeartbeat)
				{
					if(!Send(Heartbeat))
						break;
					NextHeartbeat = Now + 12s;
				}
				unsigned char aBuffer[16384];
				const int Received = axion_ws_read(pSocket.get(), aBuffer, sizeof(aBuffer));
				if(Received < 0)
					break;
				if(Received > 0)
				{
					LastInput = Now;
					if(LastInput >= NextHeartbeat - 8s)
						Delay = 1;
					const std::lock_guard Lock(m_Mutex);
					if(m_Inbox.size() >= 256)
						break;
					m_Inbox.emplace_back(reinterpret_cast<const char *>(aBuffer), Received);
				}
			}
			m_Transport = false;
			const std::lock_guard Lock(m_Mutex);
			m_Inbox.clear();
			m_Outbox.clear();
			m_Inbox.emplace_back();
		}
		unsigned char Jitter;
		secure_random_fill(&Jitter, sizeof(Jitter));
		std::unique_lock Lock(m_Mutex);
		m_Wakeup.wait_for(Lock, std::chrono::seconds(Delay) + std::chrono::milliseconds(Jitter * 3), [&] { return m_Stop.load(); });
		Delay = std::min(Delay * 2, 32);
	}
#endif
	m_WorkerExited = true;
}

void CAxionNetwork::ResetConnection()
{
	m_Id.clear();
	m_InviteJoin.clear();
	m_Accepting.clear();
	m_vInvites.clear();
	m_vUsers.clear();
	m_Room.clear();
	m_aBadgeNames.fill(std::string());
	m_MoreUsers = false;
	m_Offset = -1;
	m_NextSearch = 0;
}

bool CAxionNetwork::Queue(std::string Payload)
{
	if(m_Id.empty() || !m_Transport)
		return false;
	const std::lock_guard Lock(m_Mutex);
	if(m_Outbox.size() >= 32 || Payload.size() > 4096)
		return false;
	m_Outbox.push_back(std::move(Payload));
	return true;
}

const char *CAxionNetwork::Status() const
{
	if(!g_Config.m_AxNetworkEnabled)
		return Localize("Disabled");
	if(!m_Transport || m_Id.empty())
		return Localize("Connecting to Axion…");
	return Localize("Axion connected");
}

void CAxionNetwork::OnUpdate()
{
	const int64_t Now = time_get();
	const std::string Url = g_Config.m_AxNetworkEnabled ? g_Config.m_AxBackendUrl : "";
	if(Url != m_Url)
	{
		if(m_Thread.joinable())
		{
			m_Stop = true;
			m_Wakeup.notify_all();
			ResetConnection();
			m_Url.clear();
		}
		else
		{
			m_Url = Url;
			if(!Url.empty())
			{
				char aHash[65], aName[96], aPath[IO_MAX_PATH_LENGTH];
				sha256_str(sha256(Url.data(), Url.size()), aHash, sizeof(aHash));
				str_format(aName, sizeof(aName), "axion-installation-%s.key", aHash);
				Storage()->GetCompletePath(IStorage::TYPE_SAVE, aName, aPath, sizeof(aPath));
				UpdateProfile();
				m_Stop = false;
				m_WorkerExited = false;
				m_Thread = std::thread(&CAxionNetwork::Run, this, Url, std::string(aPath));
			}
		}
	}
	if(m_Stop && m_Thread.joinable() && m_WorkerExited.load())
	{
		m_Thread.join();
		const std::lock_guard Lock(m_Mutex);
		m_Inbox.clear();
		m_Outbox.clear();
	}
	if(!g_Config.m_AxNetworkEnabled)
		return;
	if(Now >= m_NextStatus)
	{
		UpdateProfile();
		m_NextStatus = Now + time_freq() / 4;
	}
	std::deque<std::string> Incoming;
	{
		const std::lock_guard Lock(m_Mutex);
		Incoming.swap(m_Inbox);
	}
	for(const auto &Payload : Incoming)
	{
		if(Payload.empty())
			ResetConnection();
		else
			Handle(Payload);
	}
	std::erase_if(m_vInvites, [&](const auto &Invite) {
		if(Invite.m_Expires > Now)
			return false;
		m_Accepting.erase(Invite.m_Id);
		return true;
	});
	if(!m_InviteJoin.empty())
	{
		std::string Address;
		Address.swap(m_InviteJoin);
		GameClient()->m_Menus.ConnectAxionInvite(Address.c_str());
	}
}

void CAxionNetwork::UpdateProfile()
{
	auto Writer = Message("status");
	std::string Server;
	std::vector<SPlayer> vPlayers;
	m_aLocalSlots.fill(-1);
	if(Client()->State() == IClient::STATE_ONLINE)
	{
		char aAddress[NETADDR_MAXSTRSIZE];
		m_GameAddress = Client()->ServerAddress();
		net_addr_str(&m_GameAddress, aAddress, sizeof(aAddress), true);
		Server = NumericGameEndpoint(aAddress);
		for(int Local = 0; Local < (Client()->DummyConnected() ? 2 : 1); ++Local)
		{
			const int Slot = Client()->SnapshotLocalClientId(Local != 0);
			if(Slot >= 0 && Slot < MAX_CLIENTS && GameClient()->m_aClients[Slot].m_Active &&
				ValidText(GameClient()->m_aClients[Slot].m_aName, 64) &&
				(vPlayers.empty() || vPlayers.front().m_Slot != Slot))
			{
				m_aLocalSlots[Local] = Slot;
				vPlayers.push_back({Slot, GameClient()->m_aClients[Slot].m_aName});
			}
		}
		if(vPlayers.empty())
			Server.clear();
	}
	if(m_Server != Server)
	{
		m_Server = Server;
		m_Room.clear();
		m_aBadgeNames.fill({});
	}
	const std::string Name = vPlayers.empty() ? Client()->PlayerName() : vPlayers.front().m_Name;
	Field(Writer, "name", ValidText(Name, 64) && Name.find_first_not_of(' ') != std::string::npos ? Name.c_str() : "Axion");
	Field(Writer, "build", CLIENT_RELEASE_VERSION);
	if(!Server.empty())
	{
		const auto &ServerInfo = Client()->ServerInfo();
		Field(Writer, "server", Server.c_str());
		Writer.WriteAttribute("sixup");
		Writer.WriteBoolValue(Client()->IsSixup());
		Field(Writer, "server_name", ValidText(ServerInfo.m_aName, 192) ? ServerInfo.m_aName : "DDNet");
		Writer.WriteAttribute("players");
		Writer.BeginArray();
		for(const auto &Player : vPlayers)
		{
			Writer.BeginObject();
			Field(Writer, "slot", Player.m_Slot);
			Field(Writer, "name", Player.m_Name.c_str());
			Writer.EndObject();
		}
		Writer.EndArray();
	}
	Writer.WriteAttribute("enable_invites");
	Writer.WriteBoolValue(g_Config.m_AxNetworkInvites != 0);
	Writer.WriteAttribute("global");
	Writer.WriteBoolValue(g_Config.m_AxNetworkChat != 0);
	Writer.WriteAttribute("block");
	Writer.BeginArray();
	for(const auto &Id : Ids(g_Config.m_AxNetworkBlocked))
		Writer.WriteStrValue(Id.c_str());
	Writer.EndArray();
	std::string Status = Finish(Writer);
	const std::lock_guard Lock(m_Mutex);
	m_StatusPayload = std::move(Status);
}

void CAxionNetwork::Handle(const std::string &Payload)
{
	const std::unique_ptr<json_value, decltype(&json_value_free)> pRoot(JsonParse(Payload.data(), Payload.size()), json_value_free);
	if(!pRoot || pRoot->type != json_object || ReadInt(pRoot.get(), "v") != 1)
		return;
	const auto *p = pRoot.get();
	const auto Type = ReadString(p, "type");
	const auto Id = ReadString(p, "id");
	if(Type == "ready" && IsId(Id))
	{
		ResetConnection();
		m_Id = Id;
		m_Error.clear();
	}
	if(m_Id.empty())
		return;
	if(Type == "presence_reset" && NumericGameEndpoint(ReadString(p, "server").c_str()) == m_Server)
		m_Room.clear();
	else if(Type == "presence_remove" && IsId(Id) && NumericGameEndpoint(ReadString(p, "server").c_str()) == m_Server)
		m_Room.erase(Id);
	else if(Type == "presence")
	{
		const auto *pProfile = json_object_get(p, "profile");
		const auto PeerId = ReadString(pProfile, "id");
		if(m_Server.empty() || NumericGameEndpoint(ReadString(pProfile, "server").c_str()) != m_Server || !IsId(PeerId) || m_Room.size() >= 128)
			return;
		std::vector<SPlayer> vPlayers;
		const auto *pPlayers = json_object_get(pProfile, "players");
		for(int i = 0; i < std::min(json_array_length(pPlayers), 2); ++i)
		{
			const auto *pPlayer = json_array_get(pPlayers, i);
			const int Slot = ReadInt(pPlayer, "slot");
			auto Name = ReadString(pPlayer, "name");
			if(Slot >= 0 && Slot < MAX_CLIENTS && ValidText(Name, 64))
				vPlayers.push_back({Slot, std::move(Name)});
		}
		m_Room[PeerId] = std::move(vPlayers);
	}
	else if(Type == "users")
	{
		if(ReadString(p, "query") != m_Query || ReadInt(p, "offset", 0) != m_Offset)
			return;
		const auto *pUsers = json_object_get(p, "users");
		m_vUsers.clear();
		m_MoreUsers = json_boolean_get(json_object_get(p, "more")) != 0;
		for(int i = 0; i < std::min(json_array_length(pUsers), 24); ++i)
		{
			const auto *pUser = json_array_get(pUsers, i);
			SUser User{ReadString(pUser, "id"), ReadString(pUser, "name")};
			if(IsId(User.m_Id) && ValidText(User.m_Name, 64))
				m_vUsers.push_back(std::move(User));
		}
	}
	else if(Type == "invite" || Type == "invite_sent")
	{
		const bool Incoming = Type == "invite";
		SInvite Invite{Id, {ReadString(p, "target"), ReadString(p, "name")}, {}, ReadString(p, "server_name"), 0, Incoming, json_boolean_get(json_object_get(p, "sixup")) != 0};
		int Ttl = ReadInt(p, "ttl");
		if(!IsId(Id) || !IsId(Invite.m_User.m_Id) || !ValidText(Invite.m_User.m_Name, 64) ||
			!ValidText(Invite.m_ServerName, 192, true) || Ttl < 1 || Ttl > 60 || m_vInvites.size() >= 32)
			return;
		if(Incoming)
		{
			Invite.m_Server = NumericGameEndpoint(ReadString(p, "server").c_str());
			if(!g_Config.m_AxNetworkInvites || IsBlocked(Invite.m_User.m_Id) || Invite.m_Server.empty())
				return;
		}
		Invite.m_Expires = time_get() + Ttl * time_freq();
		m_vInvites.push_back(std::move(Invite));
	}
	else if(Type == "invite_end" && IsId(Id))
	{
		std::erase_if(m_vInvites, [&](const SInvite &Invite) { return Invite.m_Id == Id; });
		m_Accepting.erase(Id);
		m_Error = ReadString(p, "code");
	}
	else if(Type == "join" && m_Accepting.erase(Id))
	{
		const auto Target = NumericGameEndpoint(ReadString(p, "server").c_str());
		const auto It = std::find_if(m_vInvites.begin(), m_vInvites.end(), [&](const SInvite &Invite) {
			return Invite.m_Incoming && Invite.m_Id == Id && Invite.m_Expires > time_get() && Invite.m_Server == Target &&
			       Invite.m_Sixup == (json_boolean_get(json_object_get(p, "sixup")) != 0);
		});
		if(It != m_vInvites.end() && Target != m_Server)
			m_InviteJoin = It->m_Sixup ? "tw-0.7+udp://" + Target : Target;
	}
	else if(Type == "chat" && ReadString(p, "scope") == "global" && IsId(Id) && g_Config.m_AxNetworkChat && !IsMuted(Id))
	{
		const auto Name = ReadString(p, "name");
		const auto Text = ReadString(p, "text");
		if(ValidText(Name, 64) && ValidText(Text, 384))
		{
			++m_ReceivedChat;
			GameClient()->m_Chat.AddAxionLine(Name.c_str(), Text.c_str());
		}
	}
	else if(Type == "error")
	{
		const auto Code = ReadString(p, "code");
		if(ValidText(Code, 64))
			m_Error = Code;
	}

	if(Type == "presence_reset" || Type == "presence_remove" || Type == "presence")
	{
		m_aBadgeNames.fill({});
		std::array<unsigned, MAX_CLIENTS> aClaims{};
		for(const auto &[PeerId, vPlayers] : m_Room)
			for(const auto &Player : vPlayers)
			{
				if(++aClaims[Player.m_Slot] == 1)
					m_aBadgeNames[Player.m_Slot] = Player.m_Name;
				else
					m_aBadgeNames[Player.m_Slot].clear();
			}
	}
}

bool CAxionNetwork::HasBadge(int Slot, const char *pName) const
{
	if(!g_Config.m_AxNetworkEnabled || !g_Config.m_AxNetworkBadges || m_Id.empty() ||
		!m_Transport || Slot < 0 || Slot >= MAX_CLIENTS || m_Server.empty() || Client()->State() != IClient::STATE_ONLINE)
		return false;
	if(net_addr_comp(&m_GameAddress, &Client()->ServerAddress()) != 0)
		return false;
	if(Slot == m_aLocalSlots[0] || (Client()->DummyConnected() && Slot == m_aLocalSlots[1]))
		return true;
	return !m_aBadgeNames[Slot].empty() && m_aBadgeNames[Slot] == pName;
}

void CAxionNetwork::DrawBadge(float X, float Y, float BoxSize, float Alpha)
{
	if(!m_Badge.IsValid())
		return;
	const float W = BoxSize * std::min(1.0f, m_BadgeAspect);
	const float H = BoxSize * std::min(1.0f, 1.0f / m_BadgeAspect);
	Graphics()->TextureSet(m_Badge);
	Graphics()->QuadsBegin();
	Graphics()->SetColor(1, 1, 1, Alpha);
	const IGraphics::CQuadItem Quad(X + (BoxSize - W) * 0.5f, Y + (BoxSize - H) * 0.5f, W, H);
	Graphics()->QuadsDrawTL(&Quad, 1);
	Graphics()->QuadsEnd();
}

void CAxionNetwork::Search(const char *pQuery, int Offset, bool Force)
{
	const int64_t Now = time_get();
	if((!Force && Now < m_NextSearch) || !ValidText(pQuery, 64, true))
		return;
	auto Writer = Message("users");
	Field(Writer, "query", pQuery);
	Field(Writer, "offset", Offset);
	if(Queue(Finish(Writer)))
	{
		m_Query = pQuery;
		m_Offset = Offset;
		m_NextSearch = Now + 5 * time_freq();
	}
}

void CAxionNetwork::Invite(const std::string &Id)
{
	if(!IsId(Id) || m_Server.empty())
		return;
	auto Writer = Message("invite");
	Field(Writer, "target", Id.c_str());
	Queue(Finish(Writer));
}

void CAxionNetwork::Answer(const std::string &Id, bool Accept, bool Incoming)
{
	if(!IsId(Id))
		return;
	auto Writer = Message(Incoming ? (Accept ? "invite_accept" : "invite_decline") : "invite_cancel");
	Field(Writer, "id", Id.c_str());
	if(Queue(Finish(Writer)) && Incoming && Accept)
		m_Accepting.insert(Id);
}

bool CAxionNetwork::IsBlocked(const std::string &Id) const
{
	return Ids(g_Config.m_AxNetworkBlocked).count(Id) != 0;
}

bool CAxionNetwork::IsMuted(const std::string &Id) const
{
	return Ids(g_Config.m_AxNetworkMuted).count(Id) != 0;
}

void CAxionNetwork::ToggleBlock(const std::string &Id)
{
	Toggle(g_Config.m_AxNetworkBlocked, Id);
	if(IsBlocked(Id))
		std::erase_if(m_vInvites, [&](const SInvite &Invite) { return Invite.m_Incoming && Invite.m_User.m_Id == Id; });
}

void CAxionNetwork::ToggleMute(const std::string &Id)
{
	Toggle(g_Config.m_AxNetworkMuted, Id);
}

bool CAxionNetwork::SendChat(const char *pText)
{
	if(!g_Config.m_AxNetworkChat || !ValidText(pText, 384))
		return false;
	auto Writer = Message("chat");
	Field(Writer, "scope", "global");
	Field(Writer, "text", pText);
	return Queue(Finish(Writer));
}

const CAxionNetwork::SInvite *CAxionNetwork::IncomingInvite() const
{
	if(!g_Config.m_AxNetworkEnabled || !g_Config.m_AxNetworkNotifications || !g_Config.m_AxNetworkInvites ||
		Client()->State() == IClient::STATE_DEMOPLAYBACK)
		return nullptr;
	const int64_t Now = time_get();
	const auto It = std::find_if(m_vInvites.begin(), m_vInvites.end(), [Now](const SInvite &Invite) {
		return Invite.m_Incoming && Invite.m_Expires > Now;
	});
	return It == m_vInvites.end() ? nullptr : &*It;
}

bool CAxionNetwork::DrawsInviteCursor() const
{
	return !GameClient()->m_GameConsole.IsActive() &&
	       (GameClient()->m_Menus.IsActive() ||
		       (Client()->State() == IClient::STATE_ONLINE &&
			       (GameClient()->m_Chat.IsActive() || GameClient()->m_Scoreboard.CursorActive()))) &&
	       IncomingInvite();
}

CUIRect CAxionNetwork::InvitePanel() const
{
	const CUIRect &Screen = *Ui()->Screen();
	const float Width = std::min(355.0f, Screen.w - 24.0f);
	return {Screen.x + (Screen.w - Width) / 2, Screen.y + 37, Width, 43};
}

vec2 CAxionNetwork::InviteCursor() const
{
	return AxionCursorForCanvas(Ui()->UpdatedMousePos(),
		vec2(Graphics()->WindowWidth(), Graphics()->WindowHeight()), Ui()->Screen()->Size());
}

static CUIRect InviteActionRect(const CUIRect &Panel, int Action)
{
	return {Panel.x + Panel.w - 85 + Action * 40.0f, Panel.y + 9, 36, 24};
}

bool CAxionNetwork::OnInput(const IInput::CEvent &Event)
{
	if(Event.m_Key != KEY_MOUSE_1)
		return false;
	if((Event.m_Flags & IInput::FLAG_RELEASE) && m_InviteMouseDown)
	{
		m_InviteMouseDown = false;
		if(Ui()->ActiveItem() == this)
			Ui()->SetActiveItem(nullptr);
		const SInvite *pInvite = IncomingInvite();
		if(pInvite && DrawsInviteCursor() && pInvite->m_Id == m_PressedInviteId && m_PressedInviteAction >= 0 &&
			InviteActionRect(InvitePanel(), m_PressedInviteAction).Inside(InviteCursor()))
			Answer(pInvite->m_Id, m_PressedInviteAction == 0);
		m_PressedInviteId.clear();
		m_PressedInviteAction = -1;
		return true;
	}
	const SInvite *pInvite = IncomingInvite();
	if(!(Event.m_Flags & IInput::FLAG_PRESS) || !pInvite || !DrawsInviteCursor())
		return false;
	const CUIRect Panel = InvitePanel();
	const vec2 Cursor = InviteCursor();
	if(!Panel.Inside(Cursor))
		return false;
	m_InviteMouseDown = true;
	if(GameClient()->m_Menus.IsActive())
		Ui()->SetActiveItem(this);
	m_PressedInviteId = pInvite->m_Id;
	m_PressedInviteAction = -1;
	for(int Action = 0; Action < 2; ++Action)
		if(InviteActionRect(Panel, Action).Inside(Cursor))
			m_PressedInviteAction = Action;
	return true;
}

void CAxionNetwork::OnRender()
{
	const SInvite *pInvite = IncomingInvite();
	if(!pInvite)
		return;
	const auto PreviousScreen = Graphics()->GetScreen();
	Ui()->MapScreen();
	const CUIRect Box = InvitePanel();
	const bool Interactive = DrawsInviteCursor();
	if(m_InviteMouseDown && GameClient()->m_Menus.IsActive())
		Ui()->CheckActiveItem(this);
	const vec2 Cursor = InviteCursor();
	AxionUi::Surface(Box, AxionUi::Panel.WithAlpha(0.96f));
	DrawBadge(Box.x + 9, Box.y + 9, 24);
	CUIRect Text{Box.x + 43, Box.y + 4, Box.w - 139, 16};
	const std::string From = pInvite->m_User.m_Name + " · " + Localize("Axion invitation");
	Ui()->DoLabel(&Text, From.c_str(), 11, TEXTALIGN_ML, {.m_MaxWidth = Text.w, .m_StopAtEnd = true});
	Text.y += 16;
	const std::string To = pInvite->m_ServerName + " · " + pInvite->m_Server;
	Ui()->DoLabel(&Text, To.c_str(), 9, TEXTALIGN_ML, {.m_MaxWidth = Text.w, .m_StopAtEnd = true});
	for(int Action = 0; Action < 2; ++Action)
	{
		const CUIRect Button = InviteActionRect(Box, Action);
		const bool Hover = Interactive && Button.Inside(Cursor);
		const bool Pressed = Hover && m_InviteMouseDown && m_PressedInviteAction == Action;
		Button.Draw(ColorRGBA(1, 1, 1, Pressed ? 0.33f : Hover ? 0.24f :
							 Interactive   ? 0.14f :
									 0.07f),
			IGraphics::CORNER_ALL, 4.0f);
		Ui()->DoLabel(&Button, Action == 0 ? "✓" : "×", 14, TEXTALIGN_MC);
	}
	if(Interactive)
		RenderTools()->RenderCursor(Cursor, 24.0f);
	Graphics()->MapScreen(PreviousScreen);
}

void CAxionNetwork::OnConsoleInit()
{
	Console()->Register("axion_invite", "s[id]", CFGFLAG_CLIENT, ConInvite, this, "Invite an Axion installation");
	Console()->Register("axion_say", "r[text]", CFGFLAG_CLIENT, ConSay, this, "Send an Axion Chat message");
	Console()->Register("axion_users", "?r[search]", CFGFLAG_CLIENT, ConUsers, this, "Search or list Axion installations");
	Console()->Register("axion_status", "", CFGFLAG_CLIENT, ConStatus, this, "Print Axion Backend status");
}

void CAxionNetwork::ConInvite(IConsole::IResult *pResult, void *pUserData)
{
	static_cast<CAxionNetwork *>(pUserData)->Invite(pResult->GetString(0));
}

void CAxionNetwork::ConSay(IConsole::IResult *pResult, void *pUserData)
{
	static_cast<CAxionNetwork *>(pUserData)->SendChat(pResult->GetString(0));
}

void CAxionNetwork::ConUsers(IConsole::IResult *pResult, void *pUserData)
{
	auto &Self = *static_cast<CAxionNetwork *>(pUserData);
	if(pResult->NumArguments())
		Self.Search(pResult->GetString(0), 0, true);
	else
		for(const auto &User : Self.Users())
		{
			const std::string Row = User.m_Id + " " + User.m_Name;
			Self.Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "axion", Row.c_str());
		}
}

void CAxionNetwork::ConStatus(IConsole::IResult *pResult, void *pUserData)
{
	auto &Self = *static_cast<CAxionNetwork *>(pUserData);
	const int Incoming = std::count_if(Self.m_vInvites.begin(), Self.m_vInvites.end(), [](const SInvite &Invite) { return Invite.m_Incoming; });
	const int Badges = std::count_if(Self.m_aBadgeNames.begin(), Self.m_aBadgeNames.end(), [](const std::string &Name) { return !Name.empty(); });
	char aStatus[512];
	str_format(aStatus, sizeof(aStatus), "%s | id=%s | game=%s | badges=%d | inbox=%d | sent=%d | global=%zu",
		Self.Status(), Self.Id().c_str(), Self.m_Server.c_str(), Badges, Incoming,
		static_cast<int>(Self.m_vInvites.size()) - Incoming, Self.m_ReceivedChat);
	Self.Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "axion", aStatus);
}
