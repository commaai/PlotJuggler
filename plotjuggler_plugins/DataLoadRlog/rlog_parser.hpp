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
#include <capnp/any.h>
#include <capnp/dynamic.h>
#include <capnp/serialize.h>

#include "common.h"
#include "common_dbc.h"

using namespace PJ;

// reads a primitive field straight from the struct data, DynamicStruct::get is slow
struct PrimitiveField
{
  enum Kind { NONE, BOOL, INT, UINT, FLOAT32, FLOAT64 };

  Kind kind = NONE;
  uint32_t offset = 0;  // in multiples of the field size
  uint32_t size = 0;  // bytes
  uint64_t default_bits = 0;

  PrimitiveField() = default;
  PrimitiveField(capnp::StructSchema::Field field);
  double read(kj::ArrayPtr<const kj::byte> data) const;
};

struct CanBusSeries
{
  std::string name;
  std::unordered_map<uint32_t, std::vector<PJ::PlotData*>> sigs;  // by address
  std::vector<PJ::PlotData*> parser_state;
};

// one node per series path, so the path is only built once
struct SeriesNode
{
  struct Field
  {
    capnp::StructSchema::Field field;
    bool skip;
    bool in_union;
    PrimitiveField primitive;
    std::unique_ptr<SeriesNode> node;
  };

  std::string path;
  PJ::PlotData* series;
  bool is_can = false;
  std::vector<Field> fields;  // struct fields
  std::vector<std::unique_ptr<SeriesNode>> items;  // list elements
  // Event fields outside the union, by active union field then field index
  std::map<const Field*, std::vector<std::unique_ptr<SeriesNode>>> root_nodes;
  std::unordered_map<uint8_t, CanBusSeries> can_series;  // by bus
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
  PrimitiveField can_src_field;
  PrimitiveField can_address_field;
  capnp::StructSchema::Field can_dat_field;
  std::vector<CanData> can_data_list;
  std::vector<uint8_t> updated_busses;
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
  bool parseCanMessage(SeriesNode& node, capnp::DynamicList::Reader listValue, double timestamp, uint64_t last_sec);
  bool parseMessage(const MessageRef serialized_msg, double &timestamp) { return false; };  // not implemented
  void selectDBCDialog();
};
