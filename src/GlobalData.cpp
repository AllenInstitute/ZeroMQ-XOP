#include "ZeroMQ.h"

#include <atomic>

// This file is part of the `ZeroMQ-XOP` project and licensed under
// BSD-3-Clause.

namespace
{

constexpr const char *PACKAGE_NAME = "ZeroMQ";

/// Maximum size of a message received by the server socket in bytes, libzmq
/// closes the connection of a client which sends a larger one
constexpr int64_t MAX_SERVER_MESSAGE_SIZE = 65536;

/// A ROUTER socket routes to one connection per identity, so every client
/// socket of every Igor Pro instance needs its own identity
std::string CreateClientIdentity()
{
  static std::atomic<uint64_t> counter{0};

  return fmt::format(FMT_STRING("zeromq xop: dealer {}-{}"), GetProcessID(),
                     counter++);
}

void ApplySocketDefaults(void *socket, SocketTypes st)
{
  int valZero = 0;
  int valOne  = 1;
  int rc      = 0;

  rc = zmq_setsockopt(socket, ZMQ_LINGER, &valZero, sizeof(valZero));
  ZEROMQ_ASSERT(rc == 0);

  rc = zmq_setsockopt(socket, ZMQ_SNDTIMEO, &valZero, sizeof(valZero));
  ZEROMQ_ASSERT(rc == 0);

  rc = zmq_setsockopt(socket, ZMQ_RCVTIMEO, &valOne, sizeof(valOne));
  ZEROMQ_ASSERT(rc == 0);

  switch(st)
  {
  case SocketTypes::Client:
  {
    const auto identity = CreateClientIdentity();
    rc                  = zmq_setsockopt(socket, ZMQ_IDENTITY, identity.c_str(),
                                         identity.length());
    ZEROMQ_ASSERT(rc == 0);
    return;
  }
  case SocketTypes::Publisher:
    // do nothing
    return;
  case SocketTypes::Server:
  {
    rc = zmq_setsockopt(socket, ZMQ_ROUTER_MANDATORY, &valOne, sizeof(valOne));
    ZEROMQ_ASSERT(rc == 0);

    rc = zmq_setsockopt(socket, ZMQ_ROUTER_HANDOVER, &valOne, sizeof(valOne));
    ZEROMQ_ASSERT(rc == 0);

    rc = zmq_setsockopt(socket, ZMQ_MAXMSGSIZE, &MAX_SERVER_MESSAGE_SIZE,
                        sizeof(MAX_SERVER_MESSAGE_SIZE));
    ZEROMQ_ASSERT(rc == 0);

    return;
  }
  case SocketTypes::Subscriber:
    // do nothing
    return;
  default:
    ASSERT(0);
  }
}

int GetZeroMQSocketConstant(SocketTypes st)
{
  switch(st)
  {
  case SocketTypes::Client:
    return ZMQ_DEALER;
  case SocketTypes::Publisher:
    return ZMQ_PUB;
  case SocketTypes::Server:
    return ZMQ_ROUTER;
  case SocketTypes::Subscriber:
    return ZMQ_SUB;
  default:
    ASSERT(0);
  }
}
} // anonymous namespace

AllSocketTypesArray GetAllSocketTypes()
{
  return AllSocketTypesArray{SocketTypes::Client, SocketTypes::Subscriber,
                             SocketTypes::Publisher, SocketTypes::Server};
}

GlobalData::GlobalData()
    : m_debugging(false), m_busyWaiting(true), m_logging(false),
      m_interceptor(false)
{
}

/// The context is created on first use, as throwing in the constructor would
/// leave Instance() unusable, also for outputting the error
void *GlobalData::GetContext()
{
  const LockGuardRec lock(m_contextLock);

  if(zmq_context == nullptr)
  {
    zmq_context = zmq_ctx_new();
    ZEROMQ_ASSERT(zmq_context != nullptr);
  }

  return zmq_context;
}

void *GlobalData::GetOrCreateSocket(SocketTypes st)
{
  auto &socketData = GetSocketTypeData(st);
  void *&socket    = socketData.m_zmq_socket;

  if(socket)
  {
    return socket;
  }

  socket = zmq_socket(GetContext(), GetZeroMQSocketConstant(st));
  ZEROMQ_ASSERT(socket != nullptr);

  DEBUG_OUTPUT("Creating {} socket {}", st, socket);

  ApplySocketDefaults(socket, st);

  return socket;
}

bool GlobalData::HasBindsOrConnections(SocketTypes st)
{
  auto &socketData = GetSocketTypeData(st);

  const LockGuard lock(socketData.m_listMutex);

  return !socketData.m_list.empty();
}

bool GlobalData::HasSocket(SocketTypes st)
{
  const LockGuardFair lock(GetMutex(st));

  auto &socketData = GetSocketTypeData(st);
  return socketData.m_zmq_socket != nullptr;
}

void GlobalData::SetDebugFlag(bool val)
{
  const LockGuardRec lock(m_settingsMutex);

  DEBUG_OUTPUT("new value={}", val);
  m_debugging = val;
}

bool GlobalData::GetDebugFlag() const
{
  return m_debugging;
}

void GlobalData::SetRecvBusyWaitingFlag(bool val)
{
  const LockGuardRec lock(m_settingsMutex);

  DEBUG_OUTPUT("new value={}", val);
  m_busyWaiting = val;
}

bool GlobalData::GetRecvBusyWaitingFlag() const
{
  return m_busyWaiting;
}

void GlobalData::SetInterceptorFlag(bool val)
{
  const LockGuardRec lock(m_settingsMutex);

  DEBUG_OUTPUT("new value={}", val);
  m_interceptor = val;
}

bool GlobalData::GetInterceptorFlag() const
{
  return m_interceptor;
}

void GlobalData::CloseConnections()
{
  if(HasSocket(SocketTypes::Subscriber))
  {
    RemoveSubscriberMessageFilter("");
  }

  for(auto st : GetAllSocketTypes())
  {
    const LockGuardFair lock(GetMutex(st));

    auto &socketData = GetSocketTypeData(st);

    if(socketData.m_zmq_socket == nullptr)
    {
      continue;
    }

    const LockGuard listLock(socketData.m_listMutex);
    auto &list = socketData.m_list;

    DEBUG_OUTPUT("SocketType {}, Connections={}", st, list.size());

    try
    {
      auto *socket = GetOrCreateSocket(st);

      for(const auto &conn : list)
      {
        int rc = 0;
        switch(st)
        {
        case SocketTypes::Server:
        case SocketTypes::Publisher:
          rc = zmq_unbind(socket, conn.c_str());
          DEBUG_OUTPUT("zmq_disconnect({}) returned={}", conn, rc);

          break;
        case SocketTypes::Client:
        case SocketTypes::Subscriber:
          rc = zmq_disconnect(socket, conn.c_str());
          DEBUG_OUTPUT("zmq_unbind({}) returned={}", conn, rc);
          break;
        default:
          ASSERT(false);
        }
        // ignore errors
      }
      list.clear();

      auto rc = zmq_close(socket);
      ZEROMQ_ASSERT(rc == 0);
      socketData.m_zmq_socket = nullptr;
    }
    catch(const std::exception &e)
    {
      DEBUG_OUTPUT("Ignoring the error of closing the {} socket: {}", st,
                   e.what());
    }
  }
}

void GlobalData::AddToListOfBindsOrConnections(const std::string &point,
                                               SocketTypes st)
{
  auto &socketData = GetSocketTypeData(st);

  const LockGuard lock(socketData.m_listMutex);

  socketData.m_list.push_back(point);
}

std::vector<std::string> GlobalData::GetListOfBindsOrConnections(SocketTypes st)
{
  auto &socketData = GetSocketTypeData(st);

  const LockGuard lock(socketData.m_listMutex);

  return socketData.m_list;
}

ConcurrentQueue<OutputMessagePtr> &GlobalData::GetXOPNoticeQueue()
{
  return m_queue;
}

void GlobalData::SetLoggingFlag(bool val)
{
  const LockGuardRec lock(m_settingsMutex);

  DEBUG_OUTPUT("new value={}", val);

  m_logging = val;
}

bool GlobalData::GetLoggingFlag() const
{
  return m_logging;
}

void GlobalData::AddLogEntry(const json &doc, MessageDirection dir)
{
  if(!GetLoggingFlag())
  {
    return;
  }

  const LockGuardRec lock(m_loggingLock);

  m_loggingSink->AddLogEntry(doc, dir);
}

void GlobalData::AddLogEntry(const json &doc, const std::string &identity,
                             MessageDirection dir)
{
  if(!GetLoggingFlag())
  {
    return;
  }

  const LockGuardRec lock(m_loggingLock);

  m_loggingSink->AddLogEntry(doc, identity, dir);
}

void GlobalData::AddLogEntry(const std::string &str)
{
  if(!GetLoggingFlag())
  {
    return;
  }

  const LockGuardRec lock(m_loggingLock);

  m_loggingSink->AddLogEntry(str);
}

void GlobalData::AddLogEntry(const std::string &str, MessageDirection dir)
{
  if(!GetLoggingFlag())
  {
    return;
  }

  const LockGuardRec lock(m_loggingLock);

  m_loggingSink->AddLogEntry(str, dir);
}

void GlobalData::AddLogEntry(const std::string &str,
                             const std::string &identity, MessageDirection dir)
{
  if(!GetLoggingFlag())
  {
    return;
  }

  const LockGuardRec lock(m_loggingLock);

  m_loggingSink->AddLogEntry(str, identity, dir);
}

void GlobalData::SetLoggingTemplate(const std::string &loggingTemplate)
{
  const LockGuardRec lock(m_loggingLock);

  m_loggingSink = std::make_unique<Logging>(PACKAGE_NAME, loggingTemplate);
}

void GlobalData::InitLogging()
{
  const LockGuardRec lock(m_loggingLock);

  m_loggingSink = std::make_unique<Logging>(PACKAGE_NAME);
}

void GlobalData::SetInterceptorFunctionName(const std::string &funcName)
{
  const LockGuardRec lock(m_interceptorLock);

  FunctionInfo fip{};
  auto rc = GetFunctionInfo(funcName.c_str(), &fip);
  if(rc != 0)
  {
    throw IgorException(NO_INTERCEPTOR_FUNC,
                        fmt::format("Function name={}", funcName));
  }

  std::array<int, 3> reqParamTypes = {HSTRING_TYPE, HSTRING_TYPE, NT_FP64};
  int badParamNumber{};
  rc = CheckFunctionForm(&fip, To<int>(reqParamTypes.size()),
                         reqParamTypes.data(), &badParamNumber, NT_FP64);
  if(rc != 0)
  {
    throw IgorException(
        INVALID_INTERCEPTOR_FUNC,
        fmt::format("Function name = {}, rc={}, badParamNumber={}", funcName,
                    rc, badParamNumber));
  }

  m_interceptorFuncName = funcName;
}

std::string GlobalData::GetInterceptorFunctionName()
{
  const LockGuardRec lock(m_interceptorLock);

  return m_interceptorFuncName;
}

void GlobalData::AddSubscriberMessageFilter(std::string filter)
{
  DEBUG_OUTPUT("filter={}", filter);

  const auto st = SocketTypes::Subscriber;

  GET_SOCKET(socket, st);

  auto it = std::find(std::begin(m_subMessageFilters),
                      std::end(m_subMessageFilters), filter);

  if(it != std::end(m_subMessageFilters))
  {
    throw IgorException(MESSAGE_FILTER_DUPLICATED);
  }

  auto rc = zmq_setsockopt(socket.get(), ZMQ_SUBSCRIBE, filter.c_str(),
                           filter.size());
  ZEROMQ_ASSERT(rc == 0);

  m_subMessageFilters.emplace_back(std::move(filter));
}

void GlobalData::RemoveSubscriberMessageFilter(const std::string &filter)
{
  DEBUG_OUTPUT("filter={}", filter);

  const auto st = SocketTypes::Subscriber;

  GET_SOCKET(socket, st);

  auto unsubscribe = [&socket](const std::string &entry) -> void
  {
    auto rc = zmq_setsockopt(socket.get(), ZMQ_UNSUBSCRIBE, entry.c_str(),
                             entry.size());
    ZEROMQ_ASSERT(rc == 0);
  };

  if(filter.empty())
  {
    for(auto &entry : m_subMessageFilters)
    {
      unsubscribe(entry);
    }
    m_subMessageFilters.clear();
  }
  else
  {
    auto it = std::find(std::begin(m_subMessageFilters),
                        std::end(m_subMessageFilters), filter);

    if(it == std::end(m_subMessageFilters))
    {
      throw IgorException(MESSAGE_FILTER_MISSING);
    }

    unsubscribe(filter);
    m_subMessageFilters.erase(it);
  }
}

FairMutex &GlobalData::GetMutex(SocketTypes st)
{
  switch(st)
  {
  case SocketTypes::Client:
    return m_client.m_mutex;
  case SocketTypes::Publisher:
    return m_pub.m_mutex;
  case SocketTypes::Server:
    return m_server.m_mutex;
  case SocketTypes::Subscriber:
    return m_sub.m_mutex;
  default:
    ASSERT(0);
  }
}

GlobalData::SocketTypeData &GlobalData::GetSocketTypeData(SocketTypes st)
{
  switch(st)
  {
  case SocketTypes::Client:
    return m_client;
  case SocketTypes::Publisher:
    return m_pub;
  case SocketTypes::Server:
    return m_server;
  case SocketTypes::Subscriber:
    return m_sub;
  default:
    ASSERT(0);
  }
}
