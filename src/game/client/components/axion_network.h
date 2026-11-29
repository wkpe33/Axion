#ifndef GAME_CLIENT_COMPONENTS_AXION_NETWORK_H
#define GAME_CLIENT_COMPONENTS_AXION_NETWORK_H

#include <base/net.h>

#include <engine/console.h>
#include <engine/graphics.h>
#include <engine/shared/protocol.h>

#include <game/client/component.h>
#include <game/client/lineinput.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

class CAxionNetwork : public CComponent
{
public:
	struct SUser
	{
		std::string m_Id;
		std::string m_Name;
	};

	struct SInvite
	{
		std::string m_Id;
		SUser m_User;
		std::string m_Server;
		std::string m_ServerName;
		int64_t m_Expires;
		bool m_Incoming;
		bool m_Sixup;
	};

	int Sizeof() const override { return sizeof(*this); }
	void OnInit() override;
	void OnStateChange(int NewState, int OldState) override;
	void OnShutdown() override;
	void OnUpdate() override;
	void OnRender() override;
	bool OnInput(const IInput::CEvent &Event) override;
	bool DrawsInviteCursor() const;
	void OnConsoleInit() override;
	bool HasBadge(int Slot, const char *pName) const;
	void DrawBadge(float X, float Y, float BoxSize, float Alpha = 1.0f);
	const char *Status() const;
	const std::string &Id() const { return m_Id; }
	const std::vector<SUser> &Users() const { return m_vUsers; }
	const std::vector<SInvite> &Invites() const { return m_vInvites; }
	const std::string &Error() const { return m_Error; }
	bool MoreUsers() const { return m_MoreUsers; }
	bool InGame() const { return !m_Server.empty(); }
	void Search(const char *pQuery, int Offset, bool Force = false);
	void Invite(const std::string &Id);
	void Answer(const std::string &Id, bool Accept, bool Incoming = true);
	bool SendChat(const char *pText);
	bool IsBlocked(const std::string &Id) const;
	bool IsMuted(const std::string &Id) const;
	void ToggleBlock(const std::string &Id);
	void ToggleMute(const std::string &Id);

private:
	struct SPlayer
	{
		int m_Slot;
		std::string m_Name;
	};

	std::thread m_Thread;
	std::atomic<bool> m_Stop{false};
	std::atomic<bool> m_Transport{false};
	std::atomic<bool> m_WorkerExited{true};
	std::mutex m_Mutex;
	std::condition_variable m_Wakeup;
	std::deque<std::string> m_Inbox;
	std::deque<std::string> m_Outbox;
	std::string m_StatusPayload;
	std::string m_Url;

	void Run(std::string Url, std::string CredentialPath);
	void StopWorker();
	bool Queue(std::string Payload);
	void Handle(const std::string &Payload);
	void UpdateProfile();
	void ResetConnection();

	std::string m_Id;
	std::string m_Server;
	NETADDR m_GameAddress{};
	std::array<int, 2> m_aLocalSlots{-1, -1};
	std::string m_InviteJoin;
	std::string m_Error;
	std::map<std::string, std::vector<SPlayer>> m_Room;
	std::array<std::string, MAX_CLIENTS> m_aBadgeNames;
	std::set<std::string> m_Accepting;
	std::vector<SUser> m_vUsers;
	std::vector<SInvite> m_vInvites;
	bool m_MoreUsers = false;
	std::string m_Query;
	int m_Offset = -1;
	int64_t m_NextStatus = 0;
	int64_t m_NextSearch = 0;

	IGraphics::CTextureHandle m_Badge;
	float m_BadgeAspect = 1.0f;
	size_t m_ReceivedChat = 0;
	const SInvite *IncomingInvite() const;
	CUIRect InvitePanel() const;
	vec2 InviteCursor() const;
	std::string m_PressedInviteId;
	int m_PressedInviteAction = -1;
	bool m_InviteMouseDown = false;
	static void ConInvite(IConsole::IResult *pResult, void *pUserData);
	static void ConSay(IConsole::IResult *pResult, void *pUserData);
	static void ConUsers(IConsole::IResult *pResult, void *pUserData);
	static void ConStatus(IConsole::IResult *pResult, void *pUserData);
};

#endif
