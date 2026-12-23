#include "Protocol.h"

static ResourceRequest ReadResources(const Json& request)
{
	ResourceRequest want;
	if (request["ram"].IsNumber())	want.ram	= request["ram"].AsDouble();
	if (request["cpu"].IsNumber())	want.cpu	= request["cpu"].AsDouble();
	if (request["gpu"].IsNumber())	want.gpu	= request["gpu"].AsDouble();
	if (request["vram"].IsNumber())	want.vram	= request["vram"].AsDouble();
	return want;
}

static std::optional<int64_t> ReadSeconds(const Json& request)
{
	if (request["forSeconds"].IsNumber())
		return request["forSeconds"].AsInt();
	return std::nullopt;
}

static Reply Error(const std::string& text)
{
	Reply reply;
	reply.status = ReplyStatus::Error;
	reply.text = "error     " + text;
	return reply;
}

static Reply Done(const std::string& text)
{
	Reply reply;
	reply.status = ReplyStatus::Ok;
	reply.text = "ok        " + text;
	return reply;
}

Reply HandleRequest(LeaseBook& book, const Json& request, uint32_t callerPid, bool ownerCommands)
{
	if (!request.IsObject())
		return Error("the request is not a JSON object.");
	const std::string& cmd = request["cmd"].AsString();
	int64_t leaseId = request["lease"].AsInt();

	if (cmd == "acquire")
	{
		AcquireRequest acquire;
		acquire.name		= request["name"].AsString();
		acquire.req			= request["req"].AsString();
		acquire.want		= ReadResources(request);
		acquire.forSeconds	= ReadSeconds(request);
		acquire.what		= request["what"].AsString();
		acquire.compose		= request["compose"].AsString();
		acquire.wait		= request["wait"].AsBool();
		return book.Acquire(acquire, callerPid);
	}
	if (cmd == "reclaim")
	{
		ReclaimRequest reclaim;
		reclaim.name		= request["name"].AsString();
		reclaim.leaseId		= leaseId;
		reclaim.req			= request["req"].AsString();
		reclaim.want		= ReadResources(request);
		reclaim.forSeconds	= ReadSeconds(request);
		if (reclaim.leaseId <= 0)
			return Error("say which lease, e.g. --lease 41.");
		return book.Reclaim(reclaim, callerPid);
	}
	if (cmd == "release" || cmd == "renew" || cmd == "attach")
	{
		if (leaseId <= 0)
			return Error("say which lease, e.g. --lease 41.");
		if (cmd == "release")
			return book.Release(leaseId, callerPid);
		if (cmd == "renew")
			return book.Renew(leaseId, callerPid);
		int64_t pid = request["pid"].AsInt();
		if (pid <= 0)
			return Error("attach needs the process ID.");
		return book.Attach(leaseId, (uint32_t)pid, callerPid);
	}
	if (cmd == "mine")
		return book.Mine(request["project"].AsString(), callerPid);
	if (cmd == "status")
		return book.Status(callerPid);

	if (ownerCommands)
	{
		if (cmd == "owner-game")
		{
			book.OwnerSetGame(request["on"].AsBool());
			return Done(std::string("game mode switched ") + (request["on"].AsBool() ? "on" : "off"));
		}
		if (cmd == "owner-release")
			return book.OwnerRelease(leaseId);
		if (cmd == "owner-grant")
			return book.OwnerGrant(request["ticket"].AsInt());
		if (cmd == "owner-suspend")
			return book.OwnerSuspend(leaseId, request["on"].AsBool());
		if (cmd == "owner-end")
			return book.OwnerEndWork(leaseId);
	}
	return Error("unknown command \"" + cmd + "\".");
}

Json ReplyToJson(const Reply& reply)
{
	Json json = Json::Object();
	json.Set("status", ReplyStatusName(reply.status));
	json.Set("text", reply.text);
	json.Set("data", reply.data);
	return json;
}
