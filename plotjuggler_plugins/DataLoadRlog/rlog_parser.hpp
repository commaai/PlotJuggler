#pragma once
#include <PlotJuggler/messageparser_base.h>
#include <QInputDialog>
#include <QDebug>

#include <map>
#include <memory>

#ifndef DYNAMIC_CAPNP
#define DYNAMIC_CAPNP  // Do not depend on generated log.capnp.h structure
#endif

#include <capnp/schema-parser.h>
#include <capnp/dynamic.h>
#include <capnp/serialize.h>

#include "common.h"
#include "common_dbc.h"

using namespace PJ;

// one node per series path, so the path is only built once
struct SeriesNode
{
  struct Field
  {
    capnp::StructSchema::Field field;
    bool skip;
    bool in_union;
    std::unique_ptr<SeriesNode> node;
  };

  std::string path;
  PJ::PlotData* series;
  bool is_can = false;
  std::vector<Field> fields;  // struct fields
  std::vector<std::unique_ptr<SeriesNode>> items;  // list elements
  // Event fields outside the union, by active union field then field index
  std::map<const Field*, std::vector<std::unique_ptr<SeriesNode>>> root_nodes;
};

class RlogMessageParser : MessageParser
{
private:
  std::unique_ptr<SeriesNode> root;
  SeriesNode& getNode(std::unique_ptr<SeriesNode>& node, const std::string& path);
  void initFields(SeriesNode& node, capnp::StructSchema schema);
  std::string dbc_name;
  std::unordered_map<uint8_t, std::shared_ptr<CANParser>> parsers;
  std::shared_ptr<CANPacker> packer;
  bool loadDBC(std::string dbc_str);
  bool show_deprecated;
  bool can_dialog_needed = true;
  const bool streaming;
  capnp::ParsedSchema schema;
  capnp::StructSchema event_struct_schema;

public:
  RlogMessageParser(const std::string& topic_name, PJ::PlotDataMapRef& plot_data, const bool streaming = false);

  capnp::StructSchema getSchema();
  bool parseMessageCereal(capnp::DynamicStruct::Reader event);
  bool parseMessageImpl(SeriesNode& node, capnp::DynamicValue::Reader value, double timestamp, uint64_t last_sec, bool is_root);
  bool parseCanMessage(const std::string& topic_name, capnp::DynamicList::Reader node, double timestamp, uint64_t last_sec);
  bool parseMessage(const MessageRef serialized_msg, double &timestamp) { return false; };  // not implemented
  void selectDBCDialog();
};
