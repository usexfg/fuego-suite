// Copyright (c) 2017-2026 Fuego Developers
// Copyright (c) 2020-2026 Elderfire Privacy Group
// Copyright (c) 2011-2017 The Cryptonote developers
// Copyright (c) 2017-2018 The Circle Foundation & Conceal Devs
// Copyright (c) 2018-2019 The TurtleCoin developers
// Copyright (c) 2016-2020 The Karbo developers
// Copyright (c) 2018-2021 Conceal Network & Conceal Devs
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "NetNode.h"

#include <algorithm>
#include <fstream>

#include <boost/foreach.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/utility/value_init.hpp>
#include <boost/format.hpp>

#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>
#include <miniupnpc/upnpdev.h>

#include <System/Context.h>
#include <System/ContextGroupTimeout.h>
#include <System/EventLock.h>
#include <System/InterruptedException.h>
#include <System/Ipv4Address.h>
#include <System/Ipv4Resolver.h>
#include <System/TcpListener.h>
#include <System/TcpConnector.h>

#include "version.h"
#include "Common/StdInputStream.h"
#include "Common/StdOutputStream.h"
#include "Common/Util.h"
#include "crypto/crypto.h"

#include <CryptoNoteConfig.h>
#include "ConnectionContext.h"
#include "LevinProtocol.h"
#include "NetworkAddressTypes.h"
#include "P2pProtocolDefinitions.h"
#include "net/Socks5.h"
#include "net/TorControl.h"

#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"
#include "Serialization/SerializationOverloads.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CommitmentIndex.h"
#include "CryptoNoteCore/Core.h"

#ifdef ENABLE_FUEGOMESH
#include "FuegoMeshtastic/MeshtasticIntegration.h"
#endif

using namespace Common;
using namespace Logging;
using namespace CryptoNote;

namespace {

size_t get_random_index_with_fixed_probability(size_t max_index) {
  //divide by zero workaround
  if (!max_index) {
    return 0;
  }

  size_t x = Crypto::rand<size_t>() % (max_index + 1);
  return (x * x * x ) / (max_index * max_index); //parabola \/
}

void addPortMapping(const Logging::LoggerRef& logger, uint32_t port, uint32_t externalPort) {
  // Add UPnP port mapping
  logger(INFO) << "Attempting to add IGD port mapping.";
  int result;
  UPNPDev *deviceList = upnpDiscover(1000, nullptr, nullptr, 0, 0, 2, &result);
  UPNPUrls urls;
  IGDdatas igdData;
  char lanAddress[64];
  result = UPNP_GetValidIGD(deviceList, &urls, &igdData, lanAddress, sizeof lanAddress);
  freeUPNPDevlist(deviceList);
  if (result != 0) {
    if (result == 1) {
      std::ostringstream portString;
      portString << port;
      if (UPNP_AddPortMapping(urls.controlURL, igdData.first.servicetype, portString.str().c_str(),
        portString.str().c_str(), lanAddress, CryptoNote::CRYPTONOTE_NAME, "TCP", 0, "0") != 0) {
        logger(ERROR) << "UPNP_AddPortMapping failed.";
      } else {
        logger(INFO, BRIGHT_GREEN) << "Added IGD port mapping.";
      }
    } else if (result == 2) {
      logger(INFO) <<  "IGD was found but reported as not connected.";
    } else if (result == 3) {
      logger(INFO) <<  "UPnP device was found but not recoginzed as IGD.";
    } else {
      logger(ERROR) << "UPNP_GetValidIGD returned an unknown result code.";
    }

    FreeUPNPUrls(&urls);
  } else {
    logger(INFO) <<  "No IGD was found.";
  }
}

bool parse_peer_from_string(NetworkAddress& pe, const std::string& node_addr) {
  return Common::parseIpAddressAndPort(pe.ip, pe.port, node_addr);
}

}


namespace CryptoNote
{
  namespace
  {
    const command_line::arg_descriptor<std::string> arg_p2p_bind_ip        = {"p2p-bind-ip", "Interface for p2p network protocol", "0.0.0.0"};
    const command_line::arg_descriptor<std::string> arg_p2p_bind_port      = {"p2p-bind-port", "Port for p2p network protocol", std::to_string(CryptoNote::P2P_DEFAULT_PORT)};
    const command_line::arg_descriptor<uint32_t>    arg_p2p_external_port  = {"p2p-external-port", "External port for p2p network protocol (if port forwarding used with NAT)", 0};
    const command_line::arg_descriptor<bool>        arg_p2p_allow_local_ip = {"allow-local-ip", "Allow local ip add to peer list, mostly in debug purposes"};
    const command_line::arg_descriptor<std::vector<std::string> > arg_p2p_add_peer   = {"add-peer", "Manually add peer to local peerlist"};
    const command_line::arg_descriptor<std::vector<std::string> > arg_p2p_add_priority_node   = {"add-priority-node", "Specify list of peers to connect to and attempt to keep the connection open"};
    const command_line::arg_descriptor<std::vector<std::string> > arg_p2p_add_exclusive_node   = {"add-exclusive-node", "Specify list of peers to connect to only."
                                                                                                  " If this option is given the options add-priority-node and seed-node are ignored"};
    const command_line::arg_descriptor<std::vector<std::string> > arg_p2p_seed_node   = {"seed-node", "Connect to a node to retrieve peer addresses, and disconnect"};
    const command_line::arg_descriptor<bool> arg_p2p_hide_my_port   =    {"hide-my-port", "Do not announce yourself as peerlist candidate", false, true};

    std::string print_peerlist_to_string(const std::list<PeerlistEntry>& pl) {
      time_t now_time = 0;
      time(&now_time);
      std::stringstream ss;
      ss << std::setfill('0') << std::setw(8) << std::hex << std::noshowbase;
      for (const auto& pe : pl) {
        ss << pe.id << "\t" << pe.adr << " \tlast_seen: " << Common::timeIntervalToString(now_time - pe.last_seen) << std::endl;
      }
      return ss.str();
    }

	std::string print_banlist_to_string(std::map<uint32_t, time_t> list) {
	  auto now = time(nullptr);
      std::stringstream ss;
      ss << std::setfill('0') << std::setw(8) << std::noshowbase;
      for (std::map<uint32_t, time_t>::const_iterator i = list.begin(); i != list.end(); ++i)
      {
        if (i->second > now) {
          ss << Common::ipAddressToString(i->first) << "\t" << Common::timeIntervalToString(i->second - now) << std::endl;
        }
      }
      return ss.str();
    }
  }


  //-----------------------------------------------------------------------------------
  // P2pConnectionContext implementation
  //-----------------------------------------------------------------------------------

  bool P2pConnectionContext::pushMessage(P2pMessage&& msg) {
    writeQueueSize += msg.size();

    if (writeQueueSize > P2P_CONNECTION_MAX_WRITE_BUFFER_SIZE) {
      logger(DEBUGGING) << *this << "Write queue overflows. Interrupt connection";
      interrupt();
      return false;
    }

    writeQueue.push_back(std::move(msg));
    queueEvent.set();
    return true;
  }

  std::vector<P2pMessage> P2pConnectionContext::popBuffer() {
    writeOperationStartTime = TimePoint();

    while (writeQueue.empty() && !stopped) {
      queueEvent.wait();
    }

    std::vector<P2pMessage> msgs(std::move(writeQueue));
    writeQueue.clear();
    writeQueueSize = 0;
    writeOperationStartTime = Clock::now();
    queueEvent.clear();
    return msgs;
  }

  uint64_t P2pConnectionContext::writeDuration(TimePoint now) const { // in milliseconds
    return writeOperationStartTime == TimePoint() ? 0 : std::chrono::duration_cast<std::chrono::milliseconds>(now - writeOperationStartTime).count();
  }

  void P2pConnectionContext::interrupt() {
    logger(DEBUGGING) << *this << "Interrupt connection";
    assert(context != nullptr);
    stopped = true;
    queueEvent.set();
    context->interrupt();
  }

  template <typename Command, typename Handler>
  int invokeAdaptor(const BinaryArray& reqBuf, BinaryArray& resBuf, P2pConnectionContext& ctx, Handler handler) {
    typedef typename Command::request Request;
    typedef typename Command::response Response;
    int command = Command::ID;

    Request req = boost::value_initialized<Request>();

    if (!LevinProtocol::decode(reqBuf, req)) {
      throw std::runtime_error("Failed to load_from_binary in command " + std::to_string(command));
    }

    Response res = boost::value_initialized<Response>();
    int ret = handler(command, req, res, ctx);
    resBuf = LevinProtocol::encode(res);
    return ret;
  }

  NodeServer::NodeServer(System::Dispatcher& dispatcher, CryptoNote::CryptoNoteProtocolHandler& payload_handler, Logging::ILogger& log) :
    m_dispatcher(dispatcher),
    m_workingContextGroup(dispatcher),
    m_payload_handler(payload_handler),
    m_allow_local_ip(false),
    m_hide_my_port(false),
    m_network_id(CRYPTONOTE_NETWORK),
    logger(log, "node_server"),
    m_stopEvent(m_dispatcher),
    m_idleTimer(m_dispatcher),
    m_timedSyncTimer(m_dispatcher),
    m_timeoutTimer(m_dispatcher),
    m_stop(false),
    // intervals
    // m_peer_handshake_idle_maker_interval(CryptoNote::P2P_DEFAULT_HANDSHAKE_INTERVAL),
    m_connections_maker_interval(1),
    m_peerlist_store_interval(60 * 30, false)
#ifdef ENABLE_FUEGOMESH
    , m_meshtasticEnabled(false)
    , m_meshtasticFallbackMode(false)
#endif
  {
#ifdef ENABLE_FUEGOMESH
    m_meshtastic = std::unique_ptr<MeshtasticIntegration>(new MeshtasticIntegration());
#endif
  }

  void NodeServer::serialize(ISerializer& s) {
    uint8_t version = 1;
    s(version, "version");

    if (version != 1) {
      return;
    }

    s(m_peerlist, "peerlist");
    s(m_config.m_peer_id, "peer_id");
  }

#define INVOKE_HANDLER(CMD, Handler)                                                                                                             \
  case CMD::ID:                                                                                                                                  \
  {                                                                                                                                              \
    ret = invokeAdaptor<CMD>(cmd.buf, out, ctx, boost::bind(Handler, this, boost::arg<1>(), boost::arg<2>(), boost::arg<3>(), boost::arg<4>())); \
    break;                                                                                                                                       \
  }

  // Commands allowed on anonymity zones (I2P/Tor).
  // Debug commands and swap gossip are filtered to prevent leaking clearnet IPs
  // or wallet public keys over privacy networks.
  static bool is_allowed_on_anonymity_zone(uint32_t command) {
    switch (command) {
      // P2P core
      case COMMAND_HANDSHAKE::ID:
      case COMMAND_TIMED_SYNC::ID:
      // Block chain protocol (needed for sync)
      case BC_COMMANDS_POOL_BASE + 1:  // NOTIFY_NEW_BLOCK
      case BC_COMMANDS_POOL_BASE + 2:  // NOTIFY_NEW_TRANSACTIONS
      case BC_COMMANDS_POOL_BASE + 3:  // NOTIFY_REQUEST_GET_OBJECTS
      case BC_COMMANDS_POOL_BASE + 4:  // NOTIFY_RESPONSE_GET_OBJECTS
      case BC_COMMANDS_POOL_BASE + 6:  // NOTIFY_REQUEST_CHAIN
      case BC_COMMANDS_POOL_BASE + 7:  // NOTIFY_RESPONSE_CHAIN_ENTRY
      case BC_COMMANDS_POOL_BASE + 8:  // NOTIFY_NEW_LITE_BLOCK
      case BC_COMMANDS_POOL_BASE + 9:  // NOTIFY_MISSING_TXS
      case BC_COMMANDS_POOL_BASE + 10: // NOTIFY_REQUEST_TX_POOL
        return true;
      default:
        return false;
    }
  }

  int NodeServer::handleCommand(const LevinProtocol::Command &cmd, BinaryArray &out, P2pConnectionContext &ctx, bool &handled)
  {
    int ret = 0;
    handled = true;

    // Filter commands on anonymity zones to prevent IP leaks
    if (is_anonymity_zone(ctx.m_zone) && !is_allowed_on_anonymity_zone(cmd.command)) {
      logger(Logging::DEBUGGING) << ctx << "Filtered command " << cmd.command
        << " on " << zone_to_string(ctx.m_zone) << " zone (privacy protection)";
      handled = false;
      return 0;
    }

    if (cmd.isResponse && cmd.command == COMMAND_TIMED_SYNC::ID)
    {
      if (!handleTimedSyncResponse(cmd.buf, ctx))
      {
        // invalid response, close connection
        ctx.m_state = CryptoNoteConnectionContext::state_shutdown;
      }
      return 0;
    }

    switch (cmd.command)
    {
      INVOKE_HANDLER(COMMAND_HANDSHAKE, &NodeServer::handle_handshake)
      INVOKE_HANDLER(COMMAND_TIMED_SYNC, &NodeServer::handle_timed_sync)
      INVOKE_HANDLER(COMMAND_PING, &NodeServer::handle_ping)

#ifdef ALLOW_DEBUG_COMMANDS
      INVOKE_HANDLER(COMMAND_REQUEST_STAT_INFO, &NodeServer::handle_get_stat_info)
      INVOKE_HANDLER(COMMAND_REQUEST_NETWORK_STATE, &NodeServer::handle_get_network_state)
      INVOKE_HANDLER(COMMAND_REQUEST_PEER_ID, &NodeServer::handle_get_peer_id)
#endif
    default:
    {
      handled = false;
      ret = m_payload_handler.handleCommand(cmd.isNotify, cmd.command, cmd.buf, out, ctx, handled);
    }
    }

    return ret;
  }

#undef INVOKE_HANDLER

  //-----------------------------------------------------------------------------------

  void NodeServer::init_options(boost::program_options::options_description& desc)
  {
    command_line::add_arg(desc, arg_p2p_bind_ip);
    command_line::add_arg(desc, arg_p2p_bind_port);
    command_line::add_arg(desc, arg_p2p_external_port);
    command_line::add_arg(desc, arg_p2p_allow_local_ip);
    command_line::add_arg(desc, arg_p2p_add_peer);
    command_line::add_arg(desc, arg_p2p_add_priority_node);
    command_line::add_arg(desc, arg_p2p_add_exclusive_node);
    command_line::add_arg(desc, arg_p2p_seed_node);
    command_line::add_arg(desc, arg_p2p_hide_my_port);
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::init_config() {
    try {
      std::string state_file_path = m_config_folder + "/" + m_p2p_state_filename;
      bool loaded = false;

      try {
        std::ifstream p2p_data;
        p2p_data.open(state_file_path, std::ios_base::binary | std::ios_base::in);

        if (!p2p_data.fail()) {
          StdInputStream inputStream(p2p_data);
          BinaryInputStreamSerializer a(inputStream);
          CryptoNote::serialize(*this, a);
          loaded = true;
        }
      } catch (std::exception&) {
      }

      if (!loaded) {
        make_default_config();
      }

      //at this moment we have hardcoded config
      m_config.m_net_config.handshake_interval = CryptoNote::P2P_DEFAULT_HANDSHAKE_INTERVAL;
      m_config.m_net_config.connections_count = CryptoNote::P2P_DEFAULT_CONNECTIONS_COUNT;
      m_config.m_net_config.packet_max_size = CryptoNote::P2P_DEFAULT_PACKET_MAX_SIZE; //20 MB limit
      m_config.m_net_config.config_id = 0; // initial config
      m_config.m_net_config.connection_timeout = CryptoNote::P2P_DEFAULT_CONNECTION_TIMEOUT;
      m_config.m_net_config.ping_connection_timeout = CryptoNote::P2P_DEFAULT_PING_CONNECTION_TIMEOUT;
      m_config.m_net_config.send_peerlist_sz = CryptoNote::P2P_DEFAULT_PEERS_IN_HANDSHAKE;

      m_first_connection_maker_call = true;
    } catch (const std::exception& e) {
      logger(ERROR) << "init_config failed: " << e.what();
      return false;
    }
    return true;
  }

  //-----------------------------------------------------------------------------------
  void NodeServer::for_each_connection(std::function<void(CryptoNoteConnectionContext&, PeerIdType)> f)
  {
    for (auto& ctx : m_connections) {
      f(ctx.second, ctx.second.peerId);
    }
  }

  //-----------------------------------------------------------------------------------
  void NodeServer::externalRelayNotifyToAll(int command, const BinaryArray &data_buff, const net_connection_id *excludeConnection)
  {
    m_dispatcher.remoteSpawn([this, command, data_buff, excludeConnection] {
      relay_notify_to_all(command, data_buff, excludeConnection);
    });
  }

  //-----------------------------------------------------------------------------------
  void NodeServer::externalRelayNotifyToStem(int command, const BinaryArray &data_buff, const net_connection_id *excludeConnection)
  {
    m_dispatcher.remoteSpawn([this, command, data_buff, excludeConnection] {
      relay_notify_stem(command, data_buff, excludeConnection);
    });
  }

  //-----------------------------------------------------------------------------------
  void NodeServer::externalRelayNotifyToList(int command, const BinaryArray &data_buff, const std::list<boost::uuids::uuid> relayList)
  {
    m_dispatcher.remoteSpawn([this, command, data_buff, relayList] {
      forEachConnection([&](P2pConnectionContext &conn) {
        if (std::find(relayList.begin(), relayList.end(), conn.m_connection_id) != relayList.end())
        {
          if (conn.peerId && (conn.m_state == CryptoNoteConnectionContext::state_normal || conn.m_state == CryptoNoteConnectionContext::state_synchronizing))
          {
            conn.pushMessage(P2pMessage(P2pMessage::NOTIFY, command, data_buff));
          }
        }
      });
    });
  }
  //-----------------------------------------------------------------------------------
  bool NodeServer::make_default_config()
  {
    m_config.m_peer_id  = Crypto::rand<uint64_t>();
    return true;
  }
  bool NodeServer::block_host(const uint32_t address_ip, time_t seconds)
  {
    m_blocked_hosts[address_ip] = time(nullptr) + seconds;
    // drop any connection to that IP
    forEachConnection([&](P2pConnectionContext& context) {
      if (context.m_remote_ip == address_ip) {
        context.m_state = CryptoNoteConnectionContext::state_shutdown;
      }
    });
	logger(INFO) << "Host " << Common::ipAddressToString(address_ip) << " blocked.";
	return true;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::unblock_host(const uint32_t address_ip)
  {
    auto i = m_blocked_hosts.find(address_ip);
    if (i == m_blocked_hosts.end()) {
      logger(INFO) << "Host " << Common::ipAddressToString(address_ip) << " is not blocked.";
      return false;
    }
    m_blocked_hosts.erase(i);
    logger(INFO) << "Host " << Common::ipAddressToString(address_ip) << " unblocked.";
    return true;
  }
  //-----------------------------------------------------------------------------------
    bool NodeServer::add_host_fail(const uint32_t address_ip)
  {
    std::unique_lock<std::mutex> lock(mutex);
    uint64_t fails = ++m_host_fails_score[address_ip];
    logger(DEBUGGING) << "Host " << Common::ipAddressToString(address_ip) << " fail score=" << fails;
	if (fails >= P2P_IP_FAILS_BEFORE_BLOCK)
    {
      auto i = m_host_fails_score.find(address_ip);
      if (i != m_host_fails_score.end()) {
        i->second = P2P_IP_FAILS_BEFORE_BLOCK / 2;
        block_host(address_ip);
        return true;
      }
      return false;
    }
	return true;
  }
//-----------------------------------------------------------------------------------
  bool NodeServer::is_addr_recently_failed(const uint32_t address_ip)
  {
    std::unique_lock<std::mutex> lock(mutex);
    auto i = m_host_fails_score.find(address_ip);
    if (i != m_host_fails_score.end())
      return true;

    return false;
  }

  bool NodeServer::is_peer_used(const AnchorPeerlistEntry &peer)
  {
    if (m_config.m_peer_id == peer.id)
      return true; //dont make connections to ourself

    for (const auto &kv : m_connections)
    {
      const auto &cntxt = kv.second;
      if (cntxt.peerId == peer.id || (!cntxt.m_is_income && peer.adr.ip == cntxt.m_remote_ip && peer.adr.port == cntxt.m_remote_port))
      {
        return true;
      }
    }
    return false;
  }

  bool NodeServer::is_remote_host_allowed(const uint32_t address_ip)
  {
    std::unique_lock<std::mutex> lock(mutex);
    auto i = m_blocked_hosts.find(address_ip);
    if (i == m_blocked_hosts.end())
      return true;
    if (time(nullptr) >= i->second)
      return unblock_host(address_ip);
    return false;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::ban_host(const uint32_t address_ip, time_t seconds)
  {
	  std::unique_lock<std::mutex> lock(mutex);
	  return block_host(address_ip, seconds);
  }

  bool NodeServer::unban_host(const uint32_t address_ip)
  {
	  std::unique_lock<std::mutex> lock(mutex);
	  return unblock_host(address_ip);
  }
  //-----------------------------------------------------------------------------------

  void NodeServer::drop_connection(CryptoNoteConnectionContext& context, bool add_fail)
  {
    if (add_fail)
      add_host_fail(context.m_remote_ip);

    context.m_state = CryptoNoteConnectionContext::state_shutdown;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::handle_command_line(const boost::program_options::variables_map& vm)
  {
    m_bind_ip = command_line::get_arg(vm, arg_p2p_bind_ip);
    m_port = command_line::get_arg(vm, arg_p2p_bind_port);
    m_external_port = command_line::get_arg(vm, arg_p2p_external_port);
    m_allow_local_ip = command_line::get_arg(vm, arg_p2p_allow_local_ip);

    if (command_line::has_arg(vm, arg_p2p_add_peer))
    {
      std::vector<std::string> perrs = command_line::get_arg(vm, arg_p2p_add_peer);
      for(const std::string& pr_str: perrs)
      {
        PeerlistEntry pe = boost::value_initialized<PeerlistEntry>();
        pe.id = Crypto::rand<uint64_t>();
        bool r = parse_peer_from_string(pe.adr, pr_str);
        if (!(r)) { logger(ERROR, BRIGHT_RED) << "Failed to parse address from string: " << pr_str; return false; }
        m_command_line_peers.push_back(pe);
      }
    }

    if (command_line::has_arg(vm,arg_p2p_add_exclusive_node)) {
      if (!parse_peers_and_add_to_container(vm, arg_p2p_add_exclusive_node, m_exclusive_peers))
        return false;
    }
    if (command_line::has_arg(vm, arg_p2p_add_priority_node)) {
      if (!parse_peers_and_add_to_container(vm, arg_p2p_add_priority_node, m_priority_peers))
        return false;
    }
    if (command_line::has_arg(vm, arg_p2p_seed_node)) {
      if (!parse_peers_and_add_to_container(vm, arg_p2p_seed_node, m_seed_nodes))
        return false;
    }

    if (command_line::has_arg(vm, arg_p2p_hide_my_port)) {
      m_hide_my_port = true;
    }

    return true;
  }

  bool NodeServer::handleConfig(const NetNodeConfig& config) {
    m_bind_ip = config.getBindIp();
    m_port = std::to_string(config.getBindPort());
    m_external_port = config.getExternalPort();
    m_allow_local_ip = config.getAllowLocalIp();

    auto peers = config.getPeers();
    std::copy(peers.begin(), peers.end(), std::back_inserter(m_command_line_peers));

    auto exclusiveNodes = config.getExclusiveNodes();
    std::copy(exclusiveNodes.begin(), exclusiveNodes.end(), std::back_inserter(m_exclusive_peers));

    auto priorityNodes = config.getPriorityNodes();
    std::copy(priorityNodes.begin(), priorityNodes.end(), std::back_inserter(m_priority_peers));

    auto seedNodes = config.getSeedNodes();
    std::copy(seedNodes.begin(), seedNodes.end(), std::back_inserter(m_seed_nodes));

    m_hide_my_port = config.getHideMyPort();

#ifdef ENABLE_FUEGOMESH
    if (config.getMeshtasticEnabled()) {
      if (!initMeshtastic(config.getMeshtasticConfig())) {
        logger(WARNING) << "Failed to initialize meshtastic, continuing without it";
      }
    }
#endif

    // Initialize network zones based on config
    if (!init_network_zones(config)) {
      logger(ERROR, BRIGHT_RED) << "Failed to initialize network zones";
      return false;
    }

    return true;
  }

  NodeServer::network_zone_data& NodeServer::get_zone(NetworkZone zone) {
    auto it = m_network_zones.find(zone);
    if (it == m_network_zones.end()) {
      // Return or create default public zone
      return m_network_zones[NetworkZone::Public];
    }
    return it->second;
  }

  bool NodeServer::init_network_zones(const NetNodeConfig& config) {
    // Public zone is always present
    auto& pub = m_network_zones[NetworkZone::Public];
    pub.enabled = true;

    // I2P zone
    if (config.getI2PEnabled()) {
      auto& i2p = m_network_zones[NetworkZone::I2P];
      i2p.enabled = true;
      i2p.proxy_host = config.getI2PSocksHost();
      i2p.proxy_port = config.getI2PSocksPort();
      logger(INFO, BRIGHT_CYAN) << "I2P zone enabled, SOCKS5 proxy: "
        << i2p.proxy_host << ":" << i2p.proxy_port;

      if (!i2p.peerlist.init(false)) {
        logger(ERROR) << "Failed to init I2P peerlist";
        return false;
      }
    }

    // Tor zone
    if (config.getTorEnabled()) {
      auto& tor = m_network_zones[NetworkZone::Tor];
      tor.enabled = true;
      tor.proxy_host = config.getTorSocksHost();
      tor.proxy_port = config.getTorSocksPort();
      logger(INFO, BRIGHT_CYAN) << "Tor zone enabled, SOCKS5 proxy: "
        << tor.proxy_host << ":" << tor.proxy_port;

      if (!tor.peerlist.init(false)) {
        logger(ERROR) << "Failed to init Tor peerlist";
        return false;
      }
    }

    // Disable public zone if restrict-to-privacy-net is set
    if (config.getRestrictToPrivacyNet()) {
      if (!config.getI2PEnabled() && !config.getTorEnabled()) {
        logger(ERROR, BRIGHT_RED) << "--p2p-restrict-to-privacy-net requires --p2p-use-i2p or --p2p-use-tor";
        return false;
      }
      m_network_zones[NetworkZone::Public].enabled = false;
      logger(INFO, BRIGHT_YELLOW) << "Clearnet P2P disabled — operating in privacy-only mode";
    }

    // Register anonymous inbound addresses
    for (const auto& ai : config.getAnonymousInbound()) {
      auto it = m_network_zones.find(ai.zone);
      if (it == m_network_zones.end() || !it->second.enabled) {
        logger(ERROR) << "Anonymous inbound address for disabled zone: " << zone_to_string(ai.zone);
        return false;
      }

      if (ai.zone == NetworkZone::I2P) {
        i2p_address addr;
        if (!i2p_address::from_string(ai.our_address, addr)) {
          logger(ERROR) << "Invalid I2P anonymous inbound address: " << ai.our_address;
          return false;
        }
        it->second.our_address = network_address(addr);
      } else if (ai.zone == NetworkZone::Tor) {
        tor_address addr;
        if (!tor_address::from_string(ai.our_address, addr)) {
          logger(ERROR) << "Invalid Tor anonymous inbound address: " << ai.our_address;
          return false;
        }
        it->second.our_address = network_address(addr);
      }

      if (ai.max_connections > 0) {
        it->second.max_in_peers = ai.max_connections;
      }

      logger(INFO) << "Anonymous inbound for " << zone_to_string(ai.zone)
        << ": " << ai.our_address << " bind=" << ai.bind_address;
    }

    return true;
  }

  bool NodeServer::try_to_connect_via_proxy(const network_address& na, NetworkZone zone,
    bool just_take_peerlist, uint64_t last_seen_stamp, PeerType peer_type)
  {
    auto zone_it = m_network_zones.find(zone);
    if (zone_it == m_network_zones.end() || !zone_it->second.enabled) {
      logger(WARNING) << "Attempted connection via disabled zone: " << zone_to_string(zone);
      return false;
    }

    const auto& zd = zone_it->second;
    std::string target_host = na.str();
    uint16_t target_port = static_cast<uint16_t>(na.port());

    // Strip the port from the target_host if it's an I2P address (port is implicit)
    if (na.is_i2p()) {
      target_host = na.as_i2p().host_str();
      target_port = i2p_address::DEFAULT_PORT;
    } else if (na.is_tor()) {
      target_host = na.as_tor().host_str();
    }

    logger(DEBUGGING) << "Connecting via " << zone_to_string(zone) << " proxy to " << target_host << ":" << target_port;

    try {
      auto result = net::socks5_connect_to(m_dispatcher, zd.proxy_host, zd.proxy_port, target_host, target_port);

      if (result.error != net::Socks5Error::Success) {
        logger(DEBUGGING) << "SOCKS5 connect to " << target_host << " failed: " << net::socks5_error_string(result.error);
        return false;
      }

      P2pConnectionContext ctx(m_dispatcher, logger.getLogger(), std::move(result.connection));
      ctx.m_connection_id = boost::uuids::random_generator()();
      ctx.m_remote_ip = 0;       // unknown for privacy connections
      ctx.m_remote_port = 0;
      ctx.m_is_income = false;
      ctx.m_started = time(nullptr);
      ctx.m_zone = zone;
      ctx.m_remote_address = na;

      CryptoNote::LevinProtocol proto(ctx.connection);
      if (!handshake(proto, ctx, just_take_peerlist)) {
        logger(DEBUGGING) << "Handshake failed with " << zone_to_string(zone) << " peer " << na;
        return false;
      }

      if (!just_take_peerlist) {
        boost::uuids::uuid connectionId = ctx.m_connection_id;
        m_connections.emplace(connectionId, std::move(ctx));
        auto connIt = m_connections.find(connectionId);
        if (connIt != m_connections.end()) {
          connIt->second.context = nullptr;
          m_workingContextGroup.spawn([this, connectionId] {
            auto it = m_connections.find(connectionId);
            if (it != m_connections.end()) {
              connectionHandler(connectionId, it->second);
            }
          });
        }
      }

      return true;
    } catch (System::InterruptedException&) {
      logger(DEBUGGING) << "Connection to " << na << " via " << zone_to_string(zone) << " interrupted";
      return false;
    } catch (const std::exception& e) {
      logger(DEBUGGING) << "Exception connecting to " << na << " via " << zone_to_string(zone) << ": " << e.what();
      return false;
    }
  }

  bool NodeServer::append_net_address(std::vector<NetworkAddress>& nodes, const std::string& addr) {
    size_t pos = addr.find_last_of(':');
    if (!(std::string::npos != pos && addr.length() - 1 != pos && 0 != pos)) {
      logger(ERROR, BRIGHT_RED) << "Failed to parse seed address from string: '" << addr << '\'';
      return false;
    }

    std::string host = addr.substr(0, pos);

    try {
      uint32_t port = Common::fromString<uint32_t>(addr.substr(pos + 1));

      System::Ipv4Resolver resolver(m_dispatcher);
      auto addr = resolver.resolve(host);
      nodes.push_back(NetworkAddress{hostToNetwork(addr.getValue()), port});

      logger(TRACE) << "Added seed node: " << nodes.back() << " (" << host << ")";

    } catch (const std::exception& e) {
      logger(ERROR, BRIGHT_YELLOW) << "Failed to resolve host name '" << host << "': " << e.what();
      return false;
    }

    return true;
  }


  //-----------------------------------------------------------------------------------

  bool NodeServer::init(const NetNodeConfig& config) {
    bool any_privacy_zone = config.getI2PEnabled() || config.getTorEnabled();

    // DNS seed resolution: skip when privacy zones are active to prevent DNS leaks.
    // DNS queries could reveal that this node is running Fuego to the DNS server.
    if (!config.getTestnet()) {
      if (any_privacy_zone && config.getRestrictToPrivacyNet()) {
        logger(INFO, BRIGHT_YELLOW) << "DNS seed resolution disabled — privacy-only mode active";
      } else {
        for (auto seed : CryptoNote::SEED_NODES) {
          append_net_address(m_seed_nodes, seed);
        }
        if (any_privacy_zone) {
          logger(WARNING, BRIGHT_YELLOW) << "DNS seed resolution is active alongside privacy zones. "
            << "Use --p2p-restrict-to-privacy-net to disable DNS seeds and prevent potential DNS leaks.";
        }
      }
    } else {
      // Testnet's own id. The old id (mainnet's with the first byte + 1) belongs
      // to nodes on the pre-2026-11-19 testnet schedule (v12 after 180), which
      // reject every block the current schedule produces.
      m_network_id = CRYPTONOTE_NETWORK_TESTNET;
    }

    if (!handleConfig(config)) {
      logger(ERROR, BRIGHT_RED) << "Failed to handle command line";
      return false;
    }

    m_config_folder = config.getConfigFolder();
    m_p2p_state_filename = config.getP2pStateFilename();

    if (!init_config()) {
      logger(ERROR, BRIGHT_RED) << "Failed to init config.";
      return false;
    }

    if (!m_peerlist.init(m_allow_local_ip)) {
      logger(ERROR, BRIGHT_RED) << "Failed to init peerlist.";
      return false;
    }

    for(auto& p: m_command_line_peers) {
      m_peerlist.append_with_peer_white(p);
    }

    //only in case if we really sure that we have external visible ip
    m_have_address = true;
    m_ip_address = 0;
    m_last_stat_request_time = 0;

    // Bind warning: if privacy zones active with wildcard bind, warn about IP leak risk
    if (any_privacy_zone && m_bind_ip == "0.0.0.0") {
      logger(WARNING, BRIGHT_RED) << "WARNING: --p2p-bind-ip is 0.0.0.0 while I2P/Tor is active. "
        << "Clearnet peers can connect and correlate your IP with your privacy zone activity. "
        << "Consider --p2p-bind-ip 127.0.0.1 or --p2p-restrict-to-privacy-net.";
    }

    // Skip clearnet listener entirely in privacy-only mode
    if (config.getRestrictToPrivacyNet()) {
      logger(INFO, BRIGHT_YELLOW) << "Clearnet P2P listener disabled — privacy-only mode";
      m_listeningPort = 0;
    } else {
      //try to bind
      logger(INFO) <<  "Binding on " << m_bind_ip << ":" << m_port;
      m_listeningPort = Common::fromString<uint16_t>(m_port);

      m_listener = System::TcpListener(m_dispatcher, System::Ipv4Address(m_bind_ip), static_cast<uint16_t>(m_listeningPort));

      logger(INFO, BRIGHT_GREEN) << "Net service bound on " << m_bind_ip << ":" << m_listeningPort;

      if(m_external_port) {
        logger(INFO) <<  "External port defined as " << m_external_port;
      }

      // UPnP: skip when any privacy zone is active — UPnP broadcasts reveal real IP
      if (any_privacy_zone) {
        logger(INFO, BRIGHT_YELLOW) << "UPnP port mapping disabled — privacy zone active";
      } else {
        addPortMapping(logger, m_listeningPort, m_external_port);
      }
    }

    if (config.getTorEnabled() && m_listeningPort > 0) {
      m_hiddenService = std::unique_ptr<CryptoNote::net::TorHiddenService>(
        new CryptoNote::net::TorHiddenService(m_dispatcher));
      std::string target = "127.0.0.1:" + std::to_string(m_listeningPort);
      if (m_hiddenService->create_hidden_service(m_listeningPort, target)) {
        std::string onion = m_hiddenService->get_onion_host();
        logger(INFO, BRIGHT_GREEN) << "Tor hidden service published: "
          << onion << ":" << m_listeningPort;
        auto& tor_zone = m_network_zones[NetworkZone::Tor];
        tor_address addr;
        if (tor_address::from_string(onion, addr, m_listeningPort)) {
          tor_zone.our_address = network_address(addr);
        }
      } else {
        logger(WARNING, BRIGHT_YELLOW)
          << "Tor hidden service creation failed. Is Tor running with ControlPort 9051?";
        m_hiddenService.reset();
      }
    }

    return true;
  }
  //-----------------------------------------------------------------------------------

  CryptoNote::CryptoNoteProtocolHandler& NodeServer::get_payload_object()
  {
    return m_payload_handler;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::run() {
    logger(INFO) <<  "Starting node server";

    m_workingContextGroup.spawn(std::bind(&NodeServer::acceptLoop, this));
    m_workingContextGroup.spawn(std::bind(&NodeServer::onIdle, this));
    m_workingContextGroup.spawn(std::bind(&NodeServer::timedSyncLoop, this));
    m_workingContextGroup.spawn(std::bind(&NodeServer::timeoutLoop, this));

    m_stopEvent.wait();

    logger(INFO) <<  "Stopping NodeServer and it's, " << m_connections.size() << " connections...";
    m_workingContextGroup.interrupt();
    m_workingContextGroup.wait();

    logger(INFO) <<  "NodeServer loop stopped";
    return true;
  }

  //-----------------------------------------------------------------------------------

  uint64_t NodeServer::get_connections_count() {
    return m_connections.size();
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::deinit()  {
#ifdef ENABLE_FUEGOMESH
    shutdownMeshtastic();
#endif
    if (m_hiddenService) {
      m_hiddenService->shutdown();
      m_hiddenService.reset();
    }
    return store_config();
  }

  //-----------------------------------------------------------------------------------

  bool NodeServer::store_config()
  {
    try {
      if (!Tools::create_directories_if_necessary(m_config_folder)) {
        logger(INFO) <<  "Failed to create data directory: " << m_config_folder;
        return false;
      }

      std::string state_file_path = m_config_folder + "/" + m_p2p_state_filename;
      std::ofstream p2p_data;
      p2p_data.open(state_file_path, std::ios_base::binary | std::ios_base::out | std::ios::trunc);
      if (p2p_data.fail())  {
        logger(INFO) <<  "Failed to save config to file " << state_file_path;
        return false;
      };

      StdOutputStream stream(p2p_data);
      BinaryOutputStreamSerializer a(stream);
      CryptoNote::serialize(*this, a);
      return true;
    } catch (const std::exception& e) {
      logger(WARNING) << "store_config failed: " << e.what();
    }

    return false;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::sendStopSignal()  {
    m_stop = true;
    logger(INFO, BRIGHT_YELLOW) << "Sending stop signal";

    // The node may be destroyed as soon as its own thread sees the signal.
    m_dispatcher.remoteSpawn([this] {
      m_stopEvent.set();
      m_payload_handler.stop();
    });
    return true;
  }

  //-----------------------------------------------------------------------------------
  bool NodeServer::handshake(CryptoNote::LevinProtocol& proto, P2pConnectionContext& context, bool just_take_peerlist) {
    COMMAND_HANDSHAKE::request arg;
    COMMAND_HANDSHAKE::response rsp;
    get_local_node_data(arg.node_data);
    m_payload_handler.get_payload_sync_data(arg.payload_data);

    if (!proto.invoke(COMMAND_HANDSHAKE::ID, arg, rsp)) {
      logger(Logging::DEBUGGING) << context << "Failed to invoke COMMAND_HANDSHAKE, closing connection.";
      return false;
    }

    context.version = rsp.node_data.version;

    if (rsp.node_data.network_id != m_network_id) {
      logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE Failed, wrong network!  (" << rsp.node_data.network_id << "), closing connection.";
      return false;
    }

    if (rsp.node_data.version < CryptoNote::P2P_MINIMUM_VERSION)
    {
      logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE Failed, peer is wrong version! ("
                                 << std::to_string(rsp.node_data.version) << "), closing connection.";
      return false;
    }
    else if ((rsp.node_data.version - CryptoNote::P2P_CURRENT_VERSION) >= CryptoNote::P2P_UPGRADE_WINDOW)
    {
      logger(Logging::WARNING) << context
                               << "COMMAND_HANDSHAKE Warning, your software may be out of date. Please visit: "
                               << "https://github.com/usexfg/fuego-suite/releases for the latest version.";
    }

    if (!handle_remote_peerlist(rsp.local_peerlist, rsp.node_data.local_time, context)) {
      add_host_fail(context.m_remote_ip);
      logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE: failed to handle_remote_peerlist(...), closing connection.";
      return false;
    }

    if (just_take_peerlist) {
      return true;
    }

    if (!m_payload_handler.process_payload_sync_data(rsp.payload_data, context, true)) {
      logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE invoked, but process_payload_sync_data returned false, dropping connection.";
      return false;
    }

    context.peerId = rsp.node_data.peer_id;

    // Update peer seen time in the correct zone's peerlist
    if (is_anonymity_zone(context.m_zone)) {
      auto zone_it = m_network_zones.find(context.m_zone);
      if (zone_it != m_network_zones.end() && zone_it->second.enabled) {
        zone_it->second.peerlist.set_peer_just_seen(rsp.node_data.peer_id, context.m_remote_ip, context.m_remote_port);
      }
    } else {
      m_peerlist.set_peer_just_seen(rsp.node_data.peer_id, context.m_remote_ip, context.m_remote_port);
    }

    if (rsp.node_data.peer_id == m_config.m_peer_id)  {
      logger(Logging::TRACE) << context << "Connection to self detected, dropping connection";
      return false;
    }

    logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE INVOKED OK";
    return true;
  }


  bool NodeServer::timedSync() {
    COMMAND_TIMED_SYNC::request arg = boost::value_initialized<COMMAND_TIMED_SYNC::request>();
    m_payload_handler.get_payload_sync_data(arg.payload_data);
    auto cmdBuf = LevinProtocol::encode<COMMAND_TIMED_SYNC::request>(arg);

    forEachConnection([&](P2pConnectionContext& conn) {
      if (conn.peerId &&
          (conn.m_state == CryptoNoteConnectionContext::state_normal ||
           conn.m_state == CryptoNoteConnectionContext::state_idle)) {
        conn.pushMessage(P2pMessage(P2pMessage::COMMAND, COMMAND_TIMED_SYNC::ID, cmdBuf));
      }
    });

    return true;
  }

  bool NodeServer::handleTimedSyncResponse(const BinaryArray& in, P2pConnectionContext& context) {
    COMMAND_TIMED_SYNC::response rsp;
    if (!LevinProtocol::decode<COMMAND_TIMED_SYNC::response>(in, rsp)) {
      return false;
    }

    if (!handle_remote_peerlist(rsp.local_peerlist, rsp.local_time, context)) {
      logger(Logging::DEBUGGING) << context << "COMMAND_TIMED_SYNC: failed to handle_remote_peerlist(...), closing connection.";
      return false;
    }

    if (!context.m_is_income) {
      m_peerlist.set_peer_just_seen(context.peerId, context.m_remote_ip, context.m_remote_port);
    }

    if (!m_payload_handler.process_payload_sync_data(rsp.payload_data, context, false)) {
      return false;
    }

    return true;
  }

  void NodeServer::forEachConnection(std::function<void(P2pConnectionContext&)> action) {

    // create copy of connection ids because the list can be changed during action
    std::vector<boost::uuids::uuid> connectionIds;
    connectionIds.reserve(m_connections.size());
    for (const auto& c : m_connections) {
      connectionIds.push_back(c.first);
    }

    for (const auto& connId : connectionIds) {
      auto it = m_connections.find(connId);
      if (it != m_connections.end()) {
        action(it->second);
      }
    }
  }

  //-----------------------------------------------------------------------------------
  bool NodeServer::is_peer_used(const PeerlistEntry& peer) {
    if(m_config.m_peer_id == peer.id)
      return true; //dont make connections to ourself

    for (const auto& kv : m_connections) {
      const auto& cntxt = kv.second;
      if(cntxt.peerId == peer.id || (!cntxt.m_is_income && peer.adr.ip == cntxt.m_remote_ip && peer.adr.port == cntxt.m_remote_port)) {
        return true;
      }
    }
    return false;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::is_addr_connected(const NetworkAddress& peer) {
    for (const auto& conn : m_connections) {
      if (!conn.second.m_is_income && peer.ip == conn.second.m_remote_ip && peer.port == conn.second.m_remote_port) {
        return true;
      }
    }
    return false;
  }

  bool NodeServer::try_to_connect_and_handshake_with_new_peer(const NetworkAddress &na, bool just_take_peerlist, uint64_t last_seen_stamp, PeerType peer_type, uint64_t first_seen_stamp)
  {
    logger(DEBUGGING) << "Connecting to " << na << " (peer_type=" << peer_type << ", last_seen: "
            << (last_seen_stamp ? Common::timeIntervalToString(time(NULL) - last_seen_stamp) : "never") << ")...";

    try {
      System::TcpConnection connection;

      try {
        System::Context<System::TcpConnection> connectionContext(m_dispatcher, [&] {
          System::TcpConnector connector(m_dispatcher);
          return connector.connect(System::Ipv4Address(Common::ipAddressToString(na.ip)), static_cast<uint16_t>(na.port));
        });

        System::Context<> timeoutContext(m_dispatcher, [&] {
          System::Timer(m_dispatcher).sleep(std::chrono::milliseconds(m_config.m_net_config.connection_timeout));
          logger(DEBUGGING) << "Connection to " << na <<" timed out, interrupt it";
          safeInterrupt(connectionContext);
        });

        connection = std::move(connectionContext.get());
      } catch (System::InterruptedException&) {
        logger(DEBUGGING) << "Connection timed out";
        return false;
      }

      P2pConnectionContext ctx(m_dispatcher, logger.getLogger(), std::move(connection));

      ctx.m_connection_id = boost::uuids::random_generator()();
      ctx.m_remote_ip = na.ip;
      ctx.m_remote_port = na.port;
      ctx.m_is_income = false;
      ctx.m_started = time(nullptr);
      ctx.m_zone = NetworkZone::Public;
      ctx.m_remote_address = network_address(na);

      try {
        System::Context<bool> handshakeContext(m_dispatcher, [&] {
          CryptoNote::LevinProtocol proto(ctx.connection);
          return handshake(proto, ctx, just_take_peerlist);
        });

        System::Context<> timeoutContext(m_dispatcher, [&] {
          // Here we use connection_timeout * 3, one for this handshake, and two for back ping from peer.
          System::Timer(m_dispatcher).sleep(std::chrono::milliseconds(m_config.m_net_config.connection_timeout * 3));
          logger(DEBUGGING) << "Handshake with " << na << " timed out, interrupt it";
          safeInterrupt(handshakeContext);
        });

        if (!handshakeContext.get()) {
          logger(DEBUGGING) << "Failed to HANDSHAKE with peer " << na;
          return false;
        }
      } catch (System::InterruptedException&) {
        logger(DEBUGGING) << "Handshake timed out";
        return false;
      }

      if (just_take_peerlist) {
        logger(Logging::DEBUGGING, Logging::BRIGHT_GREEN) << ctx << "CONNECTION HANDSHAKED OK AND CLOSED.";
        return true;
      }

      PeerlistEntry pe_local = boost::value_initialized<PeerlistEntry>();
      pe_local.adr = na;
      pe_local.id = ctx.peerId;
      pe_local.last_seen = time(nullptr);
      m_peerlist.append_with_peer_white(pe_local);

      AnchorPeerlistEntry ape = boost::value_initialized<AnchorPeerlistEntry>();
      ape.adr = na;
      ape.id = ctx.peerId;
      ape.first_seen = first_seen_stamp ? first_seen_stamp : time(nullptr);
      m_peerlist.append_with_peer_anchor(ape);

      if (m_stop) {
        throw System::InterruptedException();
      }

      auto iter = m_connections.emplace(ctx.m_connection_id, std::move(ctx)).first;
      const boost::uuids::uuid& connectionId = iter->first;
      P2pConnectionContext& connectionContext = iter->second;

      m_workingContextGroup.spawn(std::bind(&NodeServer::connectionHandler, this, std::cref(connectionId), std::ref(connectionContext)));

      return true;
    } catch (System::InterruptedException&) {
      logger(DEBUGGING) << "Connection process interrupted";
      throw;
    } catch (const std::exception& e) {
      logger(DEBUGGING) << "Connection to " << na << " failed: " << e.what();
    }

    return false;
  }

  //-----------------------------------------------------------------------------------
  bool NodeServer::make_new_connection_from_peerlist(bool use_white_list)
  {
    size_t local_peers_count = use_white_list ? m_peerlist.get_white_peers_count():m_peerlist.get_gray_peers_count();
    if(!local_peers_count)
      return false;//no peers

    size_t max_random_index = std::min<uint64_t>(local_peers_count -1, 20);

    std::set<size_t> tried_peers;

    size_t try_count = 0;
    size_t rand_count = 0;
    while(rand_count < (max_random_index+1)*3 &&  try_count < 10 && !m_stop) {
      ++rand_count;
      size_t random_index = get_random_index_with_fixed_probability(max_random_index);
      if (!(random_index < local_peers_count)) { logger(ERROR, BRIGHT_RED) << "random_starter_index < peers_local.size() failed!!"; return false; }

      if(tried_peers.count(random_index))
        continue;

      tried_peers.insert(random_index);
      PeerlistEntry pe = boost::value_initialized<PeerlistEntry>();
      bool r = use_white_list ? m_peerlist.get_white_peer_by_index(pe, random_index):m_peerlist.get_gray_peer_by_index(pe, random_index);
      if (!(r)) { logger(ERROR, BRIGHT_RED) << "Failed to get random peer from peerlist(white:" << use_white_list << ")"; return false; }

      ++try_count;

      if(is_peer_used(pe))
        continue;

      logger(DEBUGGING) << "Selected peer: " << pe.id << " " << pe.adr << " [peer_list=" << (use_white_list ? white : gray)
                        << "] last_seen: " << (pe.last_seen ? Common::timeIntervalToString(time(NULL) - pe.last_seen) : "never");

      if (!try_to_connect_and_handshake_with_new_peer(pe.adr, false, pe.last_seen, use_white_list ? white : gray))
        continue;

      return true;
    }
    return false;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::make_new_connection_from_anchor_peerlist(const std::vector<AnchorPeerlistEntry> &anchor_peerlist)
  {
    for (const auto &pe : anchor_peerlist)
    {
      logger(DEBUGGING) << "Considering connecting (out) to peer: " << pe.id << " " << Common::ipAddressToString(pe.adr.ip) << ":" << boost::lexical_cast<std::string>(pe.adr.port);

      if (is_peer_used(pe))
      {
        logger(DEBUGGING) << "Peer is used";
        continue;
      }

      if (is_addr_recently_failed(pe.adr.ip))
      {
        continue;
      }

      logger(DEBUGGING) << "Selected anchor peer: " << pe.id << " " << Common::ipAddressToString(pe.adr.ip)
                        << ":" << boost::lexical_cast<std::string>(pe.adr.port)
                        << "[peer_type=" << anchor
                        << "] first_seen: " << Common::timeIntervalToString(time(NULL) - pe.first_seen);

      if (!try_to_connect_and_handshake_with_new_peer(pe.adr, false, 0, anchor, pe.first_seen))
      {
        logger(DEBUGGING) << "Handshake failed";
        continue;
      }

      return true;
    }
    return false;
  }


  bool NodeServer::connections_maker()
  {
    if (!connect_to_peerlist(m_exclusive_peers)) {
      return false;
    }

    if (!m_exclusive_peers.empty()) {
      return true;
    }

    if(!m_peerlist.get_white_peers_count() && m_seed_nodes.size()) {
      size_t try_count = 0;
      size_t current_index = Crypto::rand<size_t>() % m_seed_nodes.size();

      while(true) {
        if(try_to_connect_and_handshake_with_new_peer(m_seed_nodes[current_index], true))
          break;

        if(++try_count > m_seed_nodes.size()) {
          logger(ERROR) << "Failed to connect to any of seed peers, continuing without seeds";
#ifdef ENABLE_FUEGOMESH
          if (m_meshtasticEnabled && !m_meshtasticFallbackMode) {
            logger(INFO) << "Attempting meshtastic fallback connection...";
            m_meshtasticFallbackMode = true;
          }
#endif
          break;
        }
        if(++current_index >= m_seed_nodes.size())
          current_index = 0;
      }
    }

    if (!connect_to_peerlist(m_priority_peers)) return false;

    size_t expected_white_connections = (m_config.m_net_config.connections_count * CryptoNote::P2P_DEFAULT_WHITELIST_CONNECTIONS_PERCENT) / 100;

    size_t conn_count = get_outgoing_connections_count();
    if(conn_count < m_config.m_net_config.connections_count)
    {
      if(conn_count < expected_white_connections)
      {

        if (!make_expected_connections_count(anchor, P2P_DEFAULT_ANCHOR_CONNECTIONS_COUNT))
          return false;

        //start from white list
        if (!make_expected_connections_count(white, expected_white_connections))
          return false;
        //and then do grey list
        if (!make_expected_connections_count(gray, m_config.m_net_config.connections_count))
          return false;
      }else
      {
        //start from grey list
        if (!make_expected_connections_count(gray, m_config.m_net_config.connections_count))
          return false;
        //and then do white list
        if (!make_expected_connections_count(white, m_config.m_net_config.connections_count))
          return false;
      }
    }

#ifdef ENABLE_FUEGOMESH
    if (m_meshtasticEnabled) {
      conn_count = get_outgoing_connections_count();
      if (conn_count < m_config.m_net_config.connections_count && m_meshtasticFallbackMode) {
        logger(INFO) << "TCP connections low (" << conn_count << "/" << m_config.m_net_config.connections_count 
                     << "), attempting meshtastic relay sync";
        if (m_meshtastic->isRunning()) {
          auto peers = m_meshtastic->getPeers();
          logger(INFO) << "Meshtastic network has " << peers.size() << " peers available";
        }
      }
    }
#endif

    return true;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::make_expected_connections_count(PeerType peer_type, size_t expected_connections)
  {
    std::vector<AnchorPeerlistEntry> apl;

    if (peer_type == anchor)
    {
      m_peerlist.get_and_empty_anchor_peerlist(apl);
    }

      size_t conn_count = get_outgoing_connections_count();
      //add new connections from white peers
      while (conn_count < expected_connections)
      {
        if (m_stopEvent.get())
          return false;

        if (peer_type == anchor && !make_new_connection_from_anchor_peerlist(apl))
        {
          break;
        }

        if (peer_type == white && !make_new_connection_from_peerlist(true))
        {
          break;
        }

        if (peer_type == gray && !make_new_connection_from_peerlist(false))
        {
          break;
        }
        conn_count = get_outgoing_connections_count();
      }
      return true;
    }

    //-----------------------------------------------------------------------------------
    size_t NodeServer::get_outgoing_connections_count()
    {
      size_t count = 0;
      for (const auto &cntxt : m_connections)
      {
        if (!cntxt.second.m_is_income)
          ++count;
      }
      return count;
    }

    //-----------------------------------------------------------------------------------
    bool NodeServer::idle_worker()
    {
      try
      {
        m_connections_maker_interval.call(std::bind(&NodeServer::connections_maker, this));
        m_peerlist_store_interval.call(std::bind(&NodeServer::store_config, this));
      } catch (std::exception& e) {
      logger(DEBUGGING) << "exception in idle_worker: " << e.what();
    }
    return true;
  }

  //-----------------------------------------------------------------------------------
  bool NodeServer::fix_time_delta(std::list<PeerlistEntry>& local_peerlist, time_t local_time, int64_t& delta)
  {
    //fix time delta
    time_t now = 0;
    time(&now);
    delta = now - local_time;

    BOOST_FOREACH(PeerlistEntry& be, local_peerlist)
    {
      if(be.last_seen > uint64_t(local_time))
      {
        logger(DEBUGGING) << "FOUND FUTURE peerlist for entry " << be.adr << " last_seen: " << be.last_seen << ", local_time(on remote node):" << local_time;
        return false;
      }
      be.last_seen += delta;
    }
    return true;
  }

  //-----------------------------------------------------------------------------------

  bool NodeServer::handle_remote_peerlist(const std::list<PeerlistEntry>& peerlist, time_t local_time, const CryptoNoteConnectionContext& context)
  {
    int64_t delta = 0;
    std::list<PeerlistEntry> peerlist_ = peerlist;
    if(!fix_time_delta(peerlist_, local_time, delta))
      return false;
    logger(Logging::TRACE) << context << "REMOTE PEERLIST: TIME_DELTA: " << delta << ", remote peerlist size=" << peerlist_.size();
    logger(Logging::TRACE) << context << "REMOTE PEERLIST: " <<  print_peerlist_to_string(peerlist_);

    // Zone-segregated peer merge: peers from a connection go ONLY into that zone's peerlist.
    // A peer discovered over I2P is stored ONLY in the I2P zone. Never leaked to clearnet.
    NetworkZone connection_zone = context.m_zone;
    if (is_anonymity_zone(connection_zone)) {
      auto zone_it = m_network_zones.find(connection_zone);
      if (zone_it != m_network_zones.end() && zone_it->second.enabled) {
        return zone_it->second.peerlist.merge_peerlist(peerlist_);
      }
      logger(Logging::DEBUGGING) << "Dropping remote peerlist for disabled zone: " << zone_to_string(connection_zone);
      return true; // not an error, just ignore
    }

    // Public zone uses the original peerlist
    return m_peerlist.merge_peerlist(peerlist_);
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::get_local_node_data(basic_node_data& node_data)
  {
    node_data.version = CryptoNote::P2P_CURRENT_VERSION;
    time_t local_time;
    time(&local_time);
    node_data.local_time = local_time;
    node_data.peer_id = m_config.m_peer_id;
    if(!m_hide_my_port)
      node_data.my_port = m_external_port ? m_external_port : m_listeningPort;
    else
      node_data.my_port = 0;
    node_data.network_id = m_network_id;
    return true;
  }
  //-----------------------------------------------------------------------------------
#ifdef ALLOW_DEBUG_COMMANDS

  bool NodeServer::check_trust(const proof_of_trust &tr) {
    uint64_t local_time = time(NULL);
    uint64_t time_delata = local_time > tr.time ? local_time - tr.time : tr.time - local_time;

    if (time_delata > 24 * 60 * 60) {
      logger(ERROR) << "check_trust failed to check time conditions, local_time=" << local_time << ", proof_time=" << tr.time;
      return false;
    }

    if (m_last_stat_request_time >= tr.time) {
      logger(ERROR) << "check_trust failed to check time conditions, last_stat_request_time=" << m_last_stat_request_time << ", proof_time=" << tr.time;
      return false;
    }

    if (m_config.m_peer_id != tr.peer_id) {
      logger(ERROR) << "check_trust failed: peer_id mismatch (passed " << tr.peer_id << ", expected " << m_config.m_peer_id << ")";
      return false;
    }

    Crypto::PublicKey pk;
    Common::podFromHex(CryptoNote::P2P_STAT_TRUSTED_PUB_KEY, pk);
    Crypto::Hash h = get_proof_of_trust_hash(tr);
    if (!Crypto::check_signature(h, pk, tr.sign)) {
      logger(ERROR) << "check_trust failed: sign check failed";
      return false;
    }

    //update last request time
    m_last_stat_request_time = tr.time;
    return true;
  }
  //-----------------------------------------------------------------------------------

  int NodeServer::handle_get_stat_info(int command, COMMAND_REQUEST_STAT_INFO::request& arg, COMMAND_REQUEST_STAT_INFO::response& rsp, P2pConnectionContext& context)
  {
    if(!check_trust(arg.tr)) {
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    }
    rsp.connections_count = get_connections_count();
    rsp.incoming_connections_count = rsp.connections_count - get_outgoing_connections_count();
    rsp.version = PROJECT_VERSION_LONG;
    rsp.os_version = Tools::get_os_version_string();
    m_payload_handler.get_stat_info(rsp.payload_info);
    return 1;
  }
  //-----------------------------------------------------------------------------------

  int NodeServer::handle_get_network_state(int command, COMMAND_REQUEST_NETWORK_STATE::request& arg, COMMAND_REQUEST_NETWORK_STATE::response& rsp, P2pConnectionContext& context)
  {
    if(!check_trust(arg.tr)) {
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    }

    for (const auto& cntxt : m_connections) {
      connection_entry ce;
      ce.adr.ip = cntxt.second.m_remote_ip;
      ce.adr.port = cntxt.second.m_remote_port;
      ce.id = cntxt.second.peerId;
      ce.is_income = cntxt.second.m_is_income;
      rsp.connections_list.push_back(ce);
    }

    m_peerlist.get_peerlist_full(rsp.local_peerlist_gray, rsp.local_peerlist_white);
    rsp.my_id = m_config.m_peer_id;
    rsp.local_time = time(NULL);
    return 1;
  }
  //-----------------------------------------------------------------------------------

  int NodeServer::handle_get_peer_id(int command, COMMAND_REQUEST_PEER_ID::request& arg, COMMAND_REQUEST_PEER_ID::response& rsp, P2pConnectionContext& context)
  {
    rsp.my_id = m_config.m_peer_id;
    return 1;
  }
#endif

  //-----------------------------------------------------------------------------------

  void NodeServer::relay_notify_to_all(int command, const BinaryArray& data_buff, const net_connection_id* excludeConnection) {
    net_connection_id excludeId = excludeConnection ? *excludeConnection : boost::value_initialized<net_connection_id>();

    forEachConnection([&](P2pConnectionContext& conn) {
      if (conn.peerId && conn.m_connection_id != excludeId &&
          (conn.m_state == CryptoNoteConnectionContext::state_normal ||
           conn.m_state == CryptoNoteConnectionContext::state_synchronizing)) {
        conn.pushMessage(P2pMessage(P2pMessage::NOTIFY, command, data_buff));
      }
    });
  }

  void NodeServer::relay_notify_stem(int command, const BinaryArray& data_buff, const net_connection_id* excludeConnection) {
    net_connection_id excludeId = excludeConnection ? *excludeConnection : boost::value_initialized<net_connection_id>();

    time_t now = time(nullptr);

    if (m_dandelionEpochEnd == 0 || now >= m_dandelionEpochEnd) {
      m_dandelionEpochEnd = now + parameters::DANDELION_EPOCH_SECONDS;

      std::vector<boost::uuids::uuid> outbound_peers;
      forEachConnection([&](P2pConnectionContext& conn) {
        if (!conn.m_is_income && conn.peerId && conn.m_connection_id != excludeId &&
            (conn.m_state == CryptoNoteConnectionContext::state_normal ||
             conn.m_state == CryptoNoteConnectionContext::state_synchronizing)) {
          outbound_peers.push_back(conn.m_connection_id);
        }
      });
      if (outbound_peers.empty()) {
        forEachConnection([&](P2pConnectionContext& conn) {
          if (conn.peerId && conn.m_connection_id != excludeId &&
              (conn.m_state == CryptoNoteConnectionContext::state_normal ||
               conn.m_state == CryptoNoteConnectionContext::state_synchronizing)) {
            outbound_peers.push_back(conn.m_connection_id);
          }
        });
      }
      if (!outbound_peers.empty()) {
        m_dandelionStemSuccessor = outbound_peers[Crypto::rand<size_t>() % outbound_peers.size()];
      } else {
        m_dandelionStemSuccessor = boost::value_initialized<boost::uuids::uuid>();
      }
    }

    if (!m_dandelionStemSuccessor.is_nil()) {
      auto it = m_connections.find(m_dandelionStemSuccessor);
      if (it != m_connections.end() && it->second.m_connection_id != excludeId &&
          (it->second.m_state == CryptoNoteConnectionContext::state_normal ||
           it->second.m_state == CryptoNoteConnectionContext::state_synchronizing)) {
        it->second.pushMessage(P2pMessage(P2pMessage::NOTIFY, command, data_buff));
        return;
      }
      m_dandelionStemSuccessor = boost::value_initialized<boost::uuids::uuid>();
    }

    std::vector<boost::uuids::uuid> outbound_peers;
    forEachConnection([&](P2pConnectionContext& conn) {
      if (!conn.m_is_income && conn.peerId && conn.m_connection_id != excludeId &&
          (conn.m_state == CryptoNoteConnectionContext::state_normal ||
           conn.m_state == CryptoNoteConnectionContext::state_synchronizing)) {
        outbound_peers.push_back(conn.m_connection_id);
      }
    });

    if (outbound_peers.empty()) {
      forEachConnection([&](P2pConnectionContext& conn) {
        if (conn.peerId && conn.m_connection_id != excludeId &&
            (conn.m_state == CryptoNoteConnectionContext::state_normal ||
             conn.m_state == CryptoNoteConnectionContext::state_synchronizing)) {
          outbound_peers.push_back(conn.m_connection_id);
        }
      });
    }

    if (!outbound_peers.empty()) {
      size_t index = Crypto::rand<size_t>() % outbound_peers.size();
      auto it = m_connections.find(outbound_peers[index]);
      if (it != m_connections.end()) {
        it->second.pushMessage(P2pMessage(P2pMessage::NOTIFY, command, data_buff));
      }
    }
  }

  //-----------------------------------------------------------------------------------
  bool NodeServer::invoke_notify_to_peer(int command, const BinaryArray& buffer, const CryptoNoteConnectionContext& context) {
    auto it = m_connections.find(context.m_connection_id);
    if (it == m_connections.end()) {
      return false;
    }

    it->second.pushMessage(P2pMessage(P2pMessage::NOTIFY, command, buffer));

    return true;
  }

  //-----------------------------------------------------------------------------------
  bool NodeServer::try_ping(basic_node_data& node_data, P2pConnectionContext& context) {
    if(!node_data.my_port) {
      return false;
    }

    uint32_t actual_ip =  context.m_remote_ip;
    if(!m_peerlist.is_ip_allowed(actual_ip)) {
      return false;
    }

    auto ip = Common::ipAddressToString(actual_ip);
    auto port = node_data.my_port;
    auto peerId = node_data.peer_id;

    try {
      COMMAND_PING::request req;
      COMMAND_PING::response rsp;
      System::Context<> pingContext(m_dispatcher, [&] {
        System::TcpConnector connector(m_dispatcher);
        auto connection = connector.connect(System::Ipv4Address(ip), static_cast<uint16_t>(port));
        LevinProtocol(connection).invoke(COMMAND_PING::ID, req, rsp);
      });

      System::Context<> timeoutContext(m_dispatcher, [&] {
        System::Timer(m_dispatcher).sleep(std::chrono::milliseconds(m_config.m_net_config.connection_timeout * 2));
        logger(DEBUGGING) << context << "Back ping timed out" << ip << ":" << port;
        safeInterrupt(pingContext);
      });

      pingContext.get();

      if (rsp.status != PING_OK_RESPONSE_STATUS_TEXT || peerId != rsp.peer_id) {
        logger(DEBUGGING) << context << "Back ping invoke wrong response \"" << rsp.status << "\" from" << ip
                                   << ":" << port << ", hsh_peer_id=" << peerId << ", rsp.peer_id=" << rsp.peer_id;
        return false;
      }
    } catch (std::exception& e) {
      logger(DEBUGGING) << context << "Back ping connection to " << ip << ":" << port << " failed: " << e.what();
      return false;
    }

    return true;
  }

  //-----------------------------------------------------------------------------------
  int NodeServer::handle_timed_sync(int command, COMMAND_TIMED_SYNC::request& arg, COMMAND_TIMED_SYNC::response& rsp, P2pConnectionContext& context)
  {
    if(!m_payload_handler.process_payload_sync_data(arg.payload_data, context, false)) {
      logger(Logging::DEBUGGING) << context << "Failed to process_payload_sync_data(), dropping connection";
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    }

    //fill response
    rsp.local_time = time(NULL);
    m_peerlist.get_peerlist_head(rsp.local_peerlist);
    m_payload_handler.get_payload_sync_data(rsp.payload_data);
    logger(Logging::TRACE) << context << "COMMAND_TIMED_SYNC";
    return 1;
  }
  //-----------------------------------------------------------------------------------

  int NodeServer::handle_handshake(int command, COMMAND_HANDSHAKE::request& arg, COMMAND_HANDSHAKE::response& rsp, P2pConnectionContext& context)
  {
    context.version = arg.node_data.version;

	if (!is_remote_host_allowed(context.m_remote_ip)) {
		logger(Logging::DEBUGGING) << context << "Banned node connected " << Common::ipAddressToString(context.m_remote_ip) << ", dropping connection.";
		context.m_state = CryptoNoteConnectionContext::state_shutdown;
		return 1;
	}

    if (arg.node_data.network_id != m_network_id) {
      add_host_fail(context.m_remote_ip);
      logger(Logging::INFO) << context << "WRONG NETWORK AGENT CONNECTED! id=" << arg.node_data.network_id;
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    }

    if (arg.node_data.version < CryptoNote::P2P_MINIMUM_VERSION) {
      logger(Logging::DEBUGGING) << context << "UNSUPPORTED NETWORK AGENT VERSION CONNECTED! version=" << std::to_string(arg.node_data.version);
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    } else if (arg.node_data.version > CryptoNote::P2P_CURRENT_VERSION) {
      logger(Logging::WARNING) << context << "Warning, your software may be out of date. Please upgrare to the latest version.";
    }

    if(!context.m_is_income) {
      add_host_fail(context.m_remote_ip);
      logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE came not from incoming connection";
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    }

    if(context.peerId) {
      logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE came, but seems that connection already have associated peer_id (double COMMAND_HANDSHAKE?)";
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    }

    if(!m_payload_handler.process_payload_sync_data(arg.payload_data, context, true))  {
      logger(Logging::DEBUGGING) << context << "COMMAND_HANDSHAKE came, but process_payload_sync_data returned false, dropping connection.";
      context.m_state = CryptoNoteConnectionContext::state_shutdown;
      return 1;
    }
    //associate peer_id with this connection
    context.peerId = arg.node_data.peer_id;

    if(arg.node_data.peer_id != m_config.m_peer_id && arg.node_data.my_port) {
      PeerIdType peer_id_l = arg.node_data.peer_id;
      uint32_t port_l = arg.node_data.my_port;

      if (try_ping(arg.node_data, context)) {
          //called only(!) if success pinged, update local peerlist
          PeerlistEntry pe;
          pe.adr.ip = context.m_remote_ip;
          pe.adr.port = port_l;
          pe.last_seen = time(nullptr);
          pe.id = peer_id_l;
          m_peerlist.append_with_peer_white(pe);

          logger(Logging::TRACE) << context << "BACK PING SUCCESS, " << Common::ipAddressToString(context.m_remote_ip) << ":" << port_l << " added to whitelist";
      }
    }

    //fill response
    m_peerlist.get_peerlist_head(rsp.local_peerlist);
    get_local_node_data(rsp.node_data);
    m_payload_handler.get_payload_sync_data(rsp.payload_data);

    logger(Logging::DEBUGGING, Logging::BRIGHT_GREEN) << "COMMAND_HANDSHAKE";
    return 1;
  }
  //-----------------------------------------------------------------------------------

  int NodeServer::handle_ping(int command, COMMAND_PING::request& arg, COMMAND_PING::response& rsp, P2pConnectionContext& context)
  {
    logger(Logging::TRACE) << context << "COMMAND_PING";
    rsp.status = PING_OK_RESPONSE_STATUS_TEXT;
    rsp.peer_id = m_config.m_peer_id;
    return 1;
  }
  //-----------------------------------------------------------------------------------


  //-----------------------------------------------------------------------------------

  bool NodeServer::log_peerlist()
  {
    std::list<PeerlistEntry> pl_wite;
    std::list<PeerlistEntry> pl_gray;
    m_peerlist.get_peerlist_full(pl_gray, pl_wite);
    logger(INFO) <<  ENDL << "Peerlist white:" << ENDL << print_peerlist_to_string(pl_wite) << ENDL << "Peerlist gray:" << ENDL << print_peerlist_to_string(pl_gray) ;
    return true;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::log_banlist()
  {
	  logger(INFO) << "Banned nodes:" << ENDL << print_banlist_to_string(m_blocked_hosts) << ENDL;
	  return true;
  }
  //-----------------------------------------------------------------------------------

  bool NodeServer::log_connections() {
    logger(INFO) <<  "Connections: \r\n" << print_connections_container() ;
    return true;
  }
  //-----------------------------------------------------------------------------------

  std::string NodeServer::print_connections_container() {

    std::stringstream ss;

    for (const auto& cntxt : m_connections) {
      ss << Common::ipAddressToString(cntxt.second.m_remote_ip) << ":" << cntxt.second.m_remote_port
        << " \t\tpeer_id " << cntxt.second.peerId
        << " \t\tconn_id " << cntxt.second.m_connection_id << (cntxt.second.m_is_income ? " INC" : " OUT")
        << std::endl;
    }

    return ss.str();
  }
  //-----------------------------------------------------------------------------------

  void NodeServer::on_connection_new(P2pConnectionContext& context)
  {
    logger(TRACE) << context << "NEW CONNECTION";
    m_payload_handler.onConnectionOpened(context);
  }
  //-----------------------------------------------------------------------------------

  void NodeServer::on_connection_close(P2pConnectionContext& context)
  {

    if (!m_stopEvent.get() && !context.m_is_income)
    {
      NetworkAddress na;
      na.ip = context.m_remote_ip;
      na.port = context.m_remote_port;

      m_peerlist.remove_from_peer_anchor(na);
    }

    logger(TRACE) << context << "CLOSE CONNECTION";
    m_payload_handler.onConnectionClosed(context);
  }

  bool NodeServer::is_priority_node(const NetworkAddress& na)
  {
    return
      (std::find(m_priority_peers.begin(), m_priority_peers.end(), na) != m_priority_peers.end()) ||
      (std::find(m_exclusive_peers.begin(), m_exclusive_peers.end(), na) != m_exclusive_peers.end());
  }

  bool NodeServer::connect_to_peerlist(const std::vector<NetworkAddress>& peers)
  {
    for(const auto& na: peers) {
      if (!is_addr_connected(na)) {
        try_to_connect_and_handshake_with_new_peer(na);
      }
    }

    return true;
  }

  bool NodeServer::parse_peers_and_add_to_container(const boost::program_options::variables_map& vm,
    const command_line::arg_descriptor<std::vector<std::string> > & arg, std::vector<NetworkAddress>& container)
  {
    std::vector<std::string> perrs = command_line::get_arg(vm, arg);

    for(const std::string& pr_str: perrs) {
      NetworkAddress na;
      if (!parse_peer_from_string(na, pr_str)) {
        logger(ERROR, BRIGHT_RED) << "Failed to parse address from string: " << pr_str;
        return false;
      }
      container.push_back(na);
    }

    return true;
  }

  void NodeServer::acceptLoop() {
    for (;;) {
      try {
        P2pConnectionContext ctx(m_dispatcher, logger.getLogger(), m_listener.accept());
        ctx.m_connection_id = boost::uuids::random_generator()();
        ctx.m_is_income = true;
        ctx.m_started = time(nullptr);
        ctx.m_zone = NetworkZone::Public; // clearnet accept loop — inbound I2P/Tor handled by SAM/HS listener

        auto addressAndPort = ctx.connection.getPeerAddressAndPort();
        ctx.m_remote_ip = hostToNetwork(addressAndPort.first.getValue());
        ctx.m_remote_port = addressAndPort.second;
        ctx.m_remote_address = network_address(ipv4_network_address(ctx.m_remote_ip, ctx.m_remote_port));

        // Rate-limit inbound connections: max per IP, max total
        {
          uint32_t hostIp = networkToHost(ctx.m_remote_ip);
          std::lock_guard<std::mutex> lock(mutex);
          auto it = m_inboundCounts.find(hostIp);
          size_t sameIpCount = (it != m_inboundCounts.end()) ? it->second : 0;
          if (sameIpCount >= P2P_MAX_INBOUND_PER_IP ||
              m_totalInboundCount >= P2P_MAX_INCOMING_CONNECTIONS) {
            logger(DEBUGGING) << "Rejecting inbound connection from "
                              << Common::ipAddressToString(ctx.m_remote_ip)
                              << " (per-IP: " << sameIpCount << ", total inbound: " << m_totalInboundCount << ")";
            continue;
          }
          m_inboundCounts[hostIp] = sameIpCount + 1;
          m_totalInboundCount++;
        }

        auto iter = m_connections.emplace(ctx.m_connection_id, std::move(ctx)).first;
        const boost::uuids::uuid& connectionId = iter->first;
        P2pConnectionContext& connection = iter->second;

        m_workingContextGroup.spawn(std::bind(&NodeServer::connectionHandler, this, std::cref(connectionId), std::ref(connection)));
      } catch (System::InterruptedException&) {
        logger(DEBUGGING) << "acceptLoop() is interrupted";
        break;
      } catch (const std::exception& e) {
        logger(DEBUGGING) << "Exception in acceptLoop: " << e.what();
      }
    }

    logger(DEBUGGING) << "acceptLoop finished";
  }

  void NodeServer::onIdle() {
    logger(DEBUGGING) << "onIdle started";

    try {
      while (!m_stop) {
        idle_worker();
        m_payload_handler.on_idle();
        m_idleTimer.sleep(std::chrono::seconds(1));
      }
    } catch (System::InterruptedException&) {
      logger(DEBUGGING) << "onIdle() is interrupted";
    } catch (std::exception& e) {
      logger(DEBUGGING) << "Exception in onIdle: " << e.what();
    }

    logger(DEBUGGING) << "onIdle finished";
  }

  void NodeServer::timeoutLoop() {
    try {
      while (!m_stop) {
        m_timeoutTimer.sleep(std::chrono::seconds(10));
        auto now = P2pConnectionContext::Clock::now();

        for (auto& kv : m_connections) {
          auto& ctx = kv.second;
          if (ctx.writeDuration(now) > P2P_DEFAULT_INVOKE_TIMEOUT) {
            logger(DEBUGGING) << ctx << "write operation timed out, stopping connection";
            safeInterrupt(ctx);
          }
        }
      }
    } catch (System::InterruptedException&) {
      logger(DEBUGGING) << "timeoutLoop() is interrupted";
    } catch (std::exception& e) {
      logger(DEBUGGING) << "Exception in timeoutLoop: " << e.what();
    }
  }

  void NodeServer::timedSyncLoop() {
    try {
      for (;;) {
        m_timedSyncTimer.sleep(std::chrono::seconds(P2P_DEFAULT_HANDSHAKE_INTERVAL));
        timedSync();
      }
    } catch (System::InterruptedException&) {
      logger(DEBUGGING) << "timedSyncLoop() is interrupted";
    } catch (std::exception& e) {
      logger(DEBUGGING) << "Exception in timedSyncLoop: " << e.what();
    }

    logger(DEBUGGING) << "timedSyncLoop finished";
  }

  void NodeServer::connectionHandler(const boost::uuids::uuid& connectionId, P2pConnectionContext& ctx) {
    // This inner context is necessary in order to stop connection handler at any moment
    System::Context<> context(m_dispatcher, [this, &connectionId, &ctx] {
      System::Context<> writeContext(m_dispatcher, std::bind(&NodeServer::writeHandler, this, std::ref(ctx)));

      try {
        on_connection_new(ctx);

        LevinProtocol proto(ctx.connection);
        LevinProtocol::Command cmd;

        for (;;) {
          if (ctx.m_state == CryptoNoteConnectionContext::state_sync_required) {
            ctx.m_state = CryptoNoteConnectionContext::state_synchronizing;
            m_payload_handler.start_sync(ctx);
          } else if (ctx.m_state == CryptoNoteConnectionContext::state_pool_sync_required) {
            ctx.m_state = CryptoNoteConnectionContext::state_normal;
            m_payload_handler.requestMissingPoolTransactions(ctx);
          }

          if (!proto.readCommand(cmd)) {
            break;
          }

          BinaryArray response;
          bool handled = false;
          auto retcode = handleCommand(cmd, response, ctx, handled);

          // send response
          if (cmd.needReply()) {
            if (!handled) {
              retcode = static_cast<int32_t>(LevinError::ERROR_CONNECTION_HANDLER_NOT_DEFINED);
              response.clear();
            }

            ctx.pushMessage(P2pMessage(P2pMessage::REPLY, cmd.command, std::move(response), retcode));
          }

          if (ctx.m_state == CryptoNoteConnectionContext::state_shutdown) {
            break;
          }
        }
      } catch (System::InterruptedException&) {
        logger(DEBUGGING) << ctx << "connectionHandler() inner context is interrupted";
      } catch (std::exception& e) {
        logger(DEBUGGING) << ctx << "Exception in connectionHandler: " << e.what();
      }

      safeInterrupt(ctx);
      safeInterrupt(writeContext);
      writeContext.wait();

      on_connection_close(ctx);
      bool wasInbound = ctx.m_is_income;
      uint32_t hostIp = 0;
      if (wasInbound) {
        hostIp = networkToHost(ctx.m_remote_ip);
        std::lock_guard<std::mutex> lock(mutex);
        auto it = m_inboundCounts.find(hostIp);
        if (it != m_inboundCounts.end() && it->second > 0) {
          if (--it->second == 0) m_inboundCounts.erase(it);
        }
        if (m_totalInboundCount > 0) m_totalInboundCount--;
      }
      m_connections.erase(connectionId);
    });

    ctx.context = &context;

    try {
      context.get();
    } catch (System::InterruptedException&) {
      logger(DEBUGGING) << "connectionHandler() is interrupted";
    }
  }

  void NodeServer::writeHandler(P2pConnectionContext& ctx) {
    logger(DEBUGGING) << ctx << "writeHandler started";

    try {
      LevinProtocol proto(ctx.connection);

      for (;;) {
        auto msgs = ctx.popBuffer();
        if (msgs.empty()) {
          break;
        }

        for (const auto& msg : msgs) {
          logger(DEBUGGING) << ctx << "msg " << msg.type << ':' << msg.command;
          switch (msg.type) {
          case P2pMessage::COMMAND:
            proto.sendMessage(msg.command, msg.buffer, true);
            break;
          case P2pMessage::NOTIFY:
            proto.sendMessage(msg.command, msg.buffer, false);
            break;
          case P2pMessage::REPLY:
            proto.sendReply(msg.command, msg.buffer, msg.returnCode);
            break;
          default:
            assert(false);
          }
        }
      }
    } catch (System::InterruptedException&) {
      // connection stopped
      logger(DEBUGGING) << ctx << "writeHandler() is interrupted";
    } catch (std::exception& e) {
      logger(DEBUGGING) << ctx << "error during write: " << e.what();
      safeInterrupt(ctx); // stop connection on write error
    }

    logger(DEBUGGING) << ctx << "writeHandler finished";
  }

  template<typename T>
  void NodeServer::safeInterrupt(T& obj) {
    try {
      obj.interrupt();
    } catch (std::exception& e) {
      logger(DEBUGGING) << "interrupt() throws exception: " << e.what();
    } catch (...) {
      logger(DEBUGGING) << "interrupt() throws unknown exception";
    }
  }

#ifdef ENABLE_FUEGOMESH
  bool NodeServer::initMeshtastic(const MeshtasticConfig& config) {
    if (!config.enabled) {
      logger(INFO) << "Meshtastic integration disabled";
      return false;
    }

    if (!m_meshtastic->initialize(config)) {
      logger(ERROR) << "Failed to initialize meshtastic: " << m_meshtastic->getErrorMessage();
      return false;
    }

    if (!m_meshtastic->start()) {
      logger(ERROR) << "Failed to start meshtastic: " << m_meshtastic->getErrorMessage();
      return false;
    }

    m_meshtasticEnabled = true;
    logger(INFO) << "Meshtastic integration started with node: " << m_meshtastic->getLocalNodeName() 
                 << " (0x" << std::hex << m_meshtastic->getLocalNodeNum() << std::dec << ")";
    
    m_meshtastic->setMessageCallback([this](const MeshtasticMessage& msg) {
      logger(DEBUGGING) << "Received meshtastic packet from 0x" << std::hex << msg.from << std::dec;
    });

    return true;
  }

  void NodeServer::shutdownMeshtastic() {
    if (m_meshtastic) {
      m_meshtastic->stop();
      m_meshtasticEnabled = false;
      m_meshtasticFallbackMode = false;
      logger(INFO) << "Meshtastic integration stopped";
    }
  }

  bool NodeServer::connectViaMeshtastic(const NetworkAddress& na) {
    if (!m_meshtasticEnabled || !m_meshtastic->isRunning()) {
      return false;
    }

    logger(DEBUGGING) << "Attempting meshtastic connection to " << Common::ipAddressToString(na.ip) << ":" << na.port;
    return false;
  }

  void NodeServer::relayBlockViaMeshtastic(const BinaryArray& blockData) {
    if (m_meshtasticEnabled && m_meshtastic->isRunning()) {
      logger(DEBUGGING) << "Relaying block via meshtastic (" << blockData.size() << " bytes)";
      m_meshtastic->broadcastBlock(blockData);
    }
  }

  void NodeServer::relayTransactionViaMeshtastic(const BinaryArray& txData) {
    if (m_meshtasticEnabled && m_meshtastic->isRunning()) {
      logger(DEBUGGING) << "Relaying transaction via meshtastic (" << txData.size() << " bytes)";
      m_meshtastic->relayTransaction(txData);
    }
  }

  bool NodeServer::relayTransactionViaMesh(const BinaryArray& txBlob) {
#ifdef ENABLE_FUEGOMESH
    if (m_meshtasticEnabled && m_meshtastic->isRunning()) {
      std::vector<uint8_t> data(txBlob.begin(), txBlob.end());
      return m_meshtastic->relayTransaction(data);
    }
#endif
    return false;
  }

  bool NodeServer::relayBlockSignalViaMesh(uint32_t height, const Crypto::Hash& blockHash) {
#ifdef ENABLE_FUEGOMESH
    if (m_meshtasticEnabled && m_meshtastic->isRunning()) {
      return m_meshtastic->sendBlockSignal(height, blockHash.data, sizeof(blockHash.data));
    }
#endif
    return false;
  }

  bool NodeServer::isMeshtasticEnabled() const {
#ifdef ENABLE_FUEGOMESH
    return m_meshtasticEnabled && m_meshtastic && m_meshtastic->isRunning();
#else
    return false;
#endif
  }
#endif

  }
