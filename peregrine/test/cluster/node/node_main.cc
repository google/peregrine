// ---------------------------------------------------------
// $ bazelisk run //peregrine/test/cluster/node:node
// ---------------------------------------------------------

#include "absl/flags/parse.h"
#include "absl/log/initialize.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "peregrine/test/cluster/node/cluster_node.h"
#include "peregrine/test/cluster/node/config.h"
#include "peregrine/test/cluster/node/control_channel.h"
#include "peregrine/test/cluster/node/flags.h"
#include "peregrine/test/cluster/node/instance.h"
#include "peregrine/test/cluster/node/p2p_mode.h"

int main(int argc, char* argv[]) {
  absl::ParseCommandLine(argc, argv);
  absl::InitializeLog();

  if (auto s = peregrine::cluster::RaiseNoFileLimit(); !s.ok()) {
    LOG(WARNING) << "Failed to raise RLIMIT_NOFILE: " << s;
  }

  auto config_or = peregrine::cluster::ReadNodeConfig();
  QCHECK_OK(config_or.status());

  if (config_or->role == peregrine::cluster::NodeRole::kOrchestrated) {
    peregrine::cluster::ControlChannel channel;
    QCHECK_OK(peregrine::cluster::ClusterNode::Run(*config_or, channel));
    return 0;
  }

  auto snapshot = config_or->role == peregrine::cluster::NodeRole::kServer
                      ? peregrine::cluster::RunP2PServer(*config_or)
                      : peregrine::cluster::RunP2PClient(*config_or);
  QCHECK_OK(snapshot.status());
  if (snapshot->transport.write.errors > 0 ||
      snapshot->transport.read.errors > 0) {
    LOG(ERROR) << "P2P node completed with transfer errors (write="
               << snapshot->transport.write.errors
               << ", read=" << snapshot->transport.read.errors << ")";
    return 1;
  }
  return 0;
}
