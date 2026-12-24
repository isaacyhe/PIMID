/* (1.14.27) Validation records (docs/validity.md).
 *
 * A file params/validity/<kind>/<preset>.yaml says what the parameter record params/<kind>/<preset>.yaml was checked
 * against: per part, the frozen test and its hash, the published source or the measured machine, the quantity, the
 * configuration range the check covered, the tolerance and the result. Every record is read and checked when the run's
 * configuration is (a malformed record, or one that names a key the simulator does not know, stops the run, rc 2).
 * At the end of the run, lines starting "[validity]" list each parameter record the run read, the checks it carries,
 * and a warning for each configuration value that lies outside a checked range (simulation.validity_report: on|off). */
#pragma once

#include <functional>
#include <ostream>
#include <string>

namespace YAML { class Node; }

namespace pimid {
namespace validity {

/* a parameter record this run read (a path under the params folder) */
void noteRecord(const std::string& file);

/* the run's configuration, after the unknown-key check: reads simulation.validity_report and, when it is on, loads and
 * checks every validation record; knownKey says whether a dotted key ("system.hosts[].num_cores") is one the simulator reads */
void setConfig(const YAML::Node& root, const std::function<bool(const std::string&)>& knownKey);

/* the end of a run: the [validity] lines, once (nothing when the report is off or no configuration was read) */
void report(std::ostream& os);

}  // namespace validity
}  // namespace pimid
