#include "rlog_parser.hpp"

#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include <QDir>
#include <QString>

RlogMessageParser::RlogMessageParser(const std::string& topic_name, PJ::PlotDataMapRef& plot_data, const bool streaming) :
  MessageParser(topic_name, plot_data), streaming(streaming)
{
  show_deprecated = std::getenv("SHOW_DEPRECATED");
  if (std::getenv("DBC_NAME") != nullptr)
  {
    can_dialog_needed = !loadDBC(std::getenv("DBC_NAME"));
  }


  // load schema
  QString schema_path(std::getenv("BASEDIR"));

  if (schema_path.isNull())
  {
    schema_path = QDir(getpwuid(getuid())->pw_dir).filePath("openpilot"); // fallback to $HOME/openpilot
  }
  schema_path = QDir(schema_path).filePath("cereal/log.capnp");
  qDebug() << "Loading schema:" << schema_path;
  schema_path.remove(0, 1);

  // Parse the schema
  auto fs = kj::newDiskFilesystem();
  capnp::SchemaParser *schema_parser = new capnp::SchemaParser;
  this->schema = schema_parser->parseFromDirectory(fs->getRoot(), kj::Path::parse(schema_path.toStdString()), nullptr);
  this->event_struct_schema = schema.getNested("Event").asStruct();
}

capnp::StructSchema RlogMessageParser::getSchema()
{
  return event_struct_schema;
}

bool RlogMessageParser::loadDBC(std::string dbc_str)
{
  if (!dbc_str.empty() && dbc_lookup(dbc_str) != nullptr) {
    dbc_name = dbc_str;  // is used later to instantiate CANParser
    packer = std::make_shared<CANPacker>(dbc_name);
    qDebug() << "Loaded DBC:" << dbc_name.c_str();
    return true;
  }
  qDebug() << "Could not load specified DBC file:" << dbc_str.c_str();
  return false;
}

PrimitiveField::PrimitiveField(capnp::StructSchema::Field field)
{
  auto proto = field.getProto();
  if (!proto.isSlot())
  {
    return;
  }

  auto slot = proto.getSlot();
  auto default_value = slot.getDefaultValue();
  offset = slot.getOffset();
  switch (field.getType().which())
  {
    case capnp::schema::Type::BOOL: kind = BOOL; default_bits = default_value.getBool(); break;
    case capnp::schema::Type::INT8: kind = INT; size = 1; default_bits = (uint8_t)default_value.getInt8(); break;
    case capnp::schema::Type::INT16: kind = INT; size = 2; default_bits = (uint16_t)default_value.getInt16(); break;
    case capnp::schema::Type::INT32: kind = INT; size = 4; default_bits = (uint32_t)default_value.getInt32(); break;
    case capnp::schema::Type::INT64: kind = INT; size = 8; default_bits = (uint64_t)default_value.getInt64(); break;
    case capnp::schema::Type::UINT8: kind = UINT; size = 1; default_bits = default_value.getUint8(); break;
    case capnp::schema::Type::UINT16: kind = UINT; size = 2; default_bits = default_value.getUint16(); break;
    case capnp::schema::Type::UINT32: kind = UINT; size = 4; default_bits = default_value.getUint32(); break;
    case capnp::schema::Type::UINT64: kind = UINT; size = 8; default_bits = default_value.getUint64(); break;
    case capnp::schema::Type::ENUM: kind = UINT; size = 2; default_bits = default_value.getEnum(); break;
    case capnp::schema::Type::FLOAT32:
    {
      kind = FLOAT32;
      size = 4;
      float default_float = default_value.getFloat32();
      memcpy(&default_bits, &default_float, size);
      break;
    }
    case capnp::schema::Type::FLOAT64:
    {
      kind = FLOAT64;
      size = 8;
      double default_double = default_value.getFloat64();
      memcpy(&default_bits, &default_double, size);
      break;
    }
    default: break;
  }
}

double PrimitiveField::read(kj::ArrayPtr<const kj::byte> data) const
{
  // a field past the end of the data has its default value
  uint64_t raw = 0;
  if (kind == BOOL)
  {
    if (offset / 8 < data.size())
    {
      raw = (data[offset / 8] >> (offset % 8)) & 1;
    }
    return (double)(raw ^ default_bits);
  }

  const size_t start = (size_t)offset * size;
  if (start + size <= data.size())
  {
    memcpy(&raw, data.begin() + start, size);
  }
  raw ^= default_bits;

  switch (kind)
  {
    case INT:
    {
      const int shift = 64 - 8 * size;
      return (double)((int64_t)(raw << shift) >> shift);
    }
    case FLOAT32:
    {
      float value;
      memcpy(&value, &raw, sizeof(value));
      return value;
    }
    case FLOAT64:
    {
      double value;
      memcpy(&value, &raw, sizeof(value));
      return value;
    }
    default: return (double)raw;
  }
}

SeriesNode& RlogMessageParser::getNode(std::unique_ptr<SeriesNode>& node, const std::string& path)
{
  if (!node)
  {
    node = std::make_unique<SeriesNode>();
    node->path = path;
    node->series = &getSeries(path);
    node->is_can = (path == "/can" || path == "/sendcan");
  }
  return *node;
}

void RlogMessageParser::initFields(SeriesNode& node, capnp::StructSchema schema)
{
  const int offset = schema.getProto().getStruct().getDiscriminantCount();
  for (const auto &field : schema.getFields())
  {
    std::string name = field.getProto().getName();

    auto &f = node.fields.emplace_back();
    f.field = field;
    const bool deprecated = name.find("DEPRECATED") != std::string::npos || (name == "deprecated" && field.getProto().isGroup());
    f.skip = !show_deprecated && deprecated;
    // field is in a union if discriminant is less than the size of the union
    // https://github.com/capnproto/capnproto/blob/master/c++/src/capnp/schema.capnp
    f.in_union = field.getProto().getDiscriminantValue() < offset;
    f.primitive = PrimitiveField(field);
  }
}

bool RlogMessageParser::parseMessageCereal(capnp::DynamicStruct::Reader event)
{
  uint64_t last_nanos = event.get("logMonoTime").as<uint64_t>();
  double time_stamp = (double)last_nanos / 1e9;
  return parseMessageImpl(getNode(root, ""), event, time_stamp, last_nanos, true);
}

bool RlogMessageParser::parseMessageImpl(SeriesNode& node, capnp::DynamicValue::Reader value, double time_stamp, uint64_t last_nanos, bool is_root)
{
  switch (value.getType())
  {
    case capnp::DynamicValue::BOOL:
    {
      node.series->pushBack({time_stamp, (double)value.as<bool>()});
      break;
    }

    case capnp::DynamicValue::INT:
    {
      node.series->pushBack({time_stamp, (double)value.as<int64_t>()});
      break;
    }

    case capnp::DynamicValue::UINT:
    {
      node.series->pushBack({time_stamp, (double)value.as<uint64_t>()});
      break;
    }

    case capnp::DynamicValue::FLOAT:
    {
      node.series->pushBack({time_stamp, (double)value.as<double>()});
      break;
    }

    case capnp::DynamicValue::LIST:
    {
      if (node.is_can)
      {
        if (can_dialog_needed && !streaming)
        {
          selectDBCDialog();  // prompts for and loads DBC
        }
        parseCanMessage(node, value.as<capnp::DynamicList>(), time_stamp, last_nanos);
      }
      else
      {
        // TODO: Parse lists properly
        auto listValue = value.as<capnp::DynamicList>();
        if (node.items.size() < listValue.size())
        {
          node.items.resize(listValue.size());
        }
        for (uint32_t i = 0; i < listValue.size(); i++)
        {
          if (!node.items[i])
          {
            getNode(node.items[i], node.path + '/' + std::to_string(i));
          }
          parseMessageImpl(*node.items[i], listValue[i], time_stamp, last_nanos, false);
        }
      }
      break;
    }

    case capnp::DynamicValue::ENUM:
    {
      auto enumValue = value.as<capnp::DynamicEnum>();
      node.series->pushBack({time_stamp, (double)enumValue.getRaw()});
      break;
    }

    case capnp::DynamicValue::STRUCT:
    {
      auto structValue = value.as<capnp::DynamicStruct>();
      if (node.fields.empty())
      {
        initFields(node, structValue.getSchema());
      }

      SeriesNode::Field *active = nullptr;
      KJ_IF_MAYBE(e_, structValue.which())
      {
        active = &node.fields[e_->getIndex()];
      }
      // skips root structs that are deprecated
      if (active != nullptr && active->skip)
      {
        break;
      }

      auto data = capnp::AnyStruct::Reader(structValue).getDataSection();
      for (auto &f : node.fields)
      {
        const bool is_primitive = f.primitive.kind != PrimitiveField::NONE;
        if (f.skip || (f.in_union && &f != active) || (!is_primitive && !structValue.has(f.field)))
        {
          continue;
        }

        if (!is_root || f.in_union)
        {
          if (!f.node)
          {
            getNode(f.node, node.path + '/' + f.field.getProto().getName().cStr());
          }
          if (is_primitive)
          {
            f.node->series->pushBack({time_stamp, f.primitive.read(data)});
          }
          else
          {
            parseMessageImpl(*f.node, structValue.get(f.field), time_stamp, last_nanos, false);
          }
        }
        else
        {
          // Event fields outside the union go under the name of the active union field
          auto &root_nodes = node.root_nodes[active];
          if (root_nodes.empty())
          {
            root_nodes.resize(node.fields.size() + 1);  // last one is __logMonoTimeSeconds
          }

          std::string name = f.field.getProto().getName();
          auto &root_node = root_nodes[f.field.getIndex()];
          if (!root_node)
          {
            std::string structName = (active != nullptr) ? active->field.getProto().getName().cStr() : "";
            std::string prefix = node.path + '/' + structName + "/__";
            getNode(root_node, prefix + name);
            if (name == "logMonoTime")
            {
              getNode(root_nodes.back(), prefix + "logMonoTimeSeconds");
            }
          }

          auto fieldValue = structValue.get(f.field);
          parseMessageImpl(*root_node, fieldValue, time_stamp, last_nanos, false);
          if (name == "logMonoTime")
          {
            parseMessageImpl(*root_nodes.back(), ((double)fieldValue.as<double>())*1e-9, time_stamp, last_nanos, false);
          }
        }
      }
      break;
    }

    default:
    {
      // We currently don't support: DATA, ANY_POINTER, TEXT, CAPABILITIES, VOID
      break;
    }
  }
  return true;
}

bool RlogMessageParser::parseCanMessage(
  SeriesNode& node, capnp::DynamicList::Reader listValue, double time_stamp, uint64_t last_nanos)
{
  if (dbc_name.empty()) {
    return false;
  }

  if (can_src_field.kind == PrimitiveField::NONE) {
    auto schema = listValue.getSchema().getStructElementType();
    can_src_field = PrimitiveField(schema.getFieldByName("src"));
    can_address_field = PrimitiveField(schema.getFieldByName("address"));
    can_dat_field = schema.getFieldByName("dat");
  }

  updated_busses.clear();
  can_data_list.resize(1);
  CanData &can_data = can_data_list[0];
  can_data.nanos = last_nanos;
  can_data.frames.clear();
  for(auto elem : listValue) {
    auto value = elem.as<capnp::DynamicStruct>();
    auto data = capnp::AnyStruct::Reader(value).getDataSection();
    uint8_t bus = can_src_field.read(data);
    if (parsers.find(bus) == parsers.end()) {
      parsers[bus] = std::make_shared<CANParser>(bus, dbc_name, true, true);
      parsers[bus]->first_nanos = last_nanos;
    }

    if (std::find(updated_busses.begin(), updated_busses.end(), bus) == updated_busses.end()) {
      updated_busses.push_back(bus);
    }

    auto dat = value.get(can_dat_field).as<capnp::Data>();
    if (dat.size() > 64) continue;  // shouldn't ever happen

    auto &frame = can_data.frames.emplace_back();
    frame.src = bus;
    frame.address = can_address_field.read(data);
    frame.dat.assign(dat.begin(), dat.end());
  }

  for (uint8_t bus : updated_busses) {
    auto &parser = parsers[bus];
    auto &bus_series = node.can_series[bus];
    if (bus_series.name.empty()) {
      bus_series.name = node.path + '/' + std::to_string(bus);
    }
    auto updated_addresses = parser->update(can_data_list);
    for (auto address : updated_addresses) {
      // TODO: plot all updated values
      auto *state = parser->getMessageState(address);
      auto &signal_series = bus_series.sigs[address];
      if (signal_series.empty()) {
        for (const auto &sig : state->parse_sigs) {
          signal_series.push_back(&getSeries(bus_series.name + '/' + state->name + '/' + sig.name));
        }
      }
      for (int i = 0; i < signal_series.size(); ++i) {
        signal_series[i]->pushBack({time_stamp, (double) state->vals[i]});
      }
    }

    // parser state
    if (bus_series.parser_state.empty()) {
      for (auto name : {"can_valid", "bus_timeout", "bus_timeout_threshold", "first_nanos", "last_nonempty_nanos", "can_invalid_cnt"}) {
        bus_series.parser_state.push_back(&getSeries(bus_series.name + "/__CANParser/" + name));
      }
    }
    const double parser_state[] = {
      (double)parser->can_valid,
      (double)parser->bus_timeout,
      (double)parser->bus_timeout_threshold,
      (double)parser->first_nanos,
      (double)parser->last_nonempty_nanos,
      (double)parser->can_invalid_cnt,
    };
    for (int i = 0; i < bus_series.parser_state.size(); ++i) {
      bus_series.parser_state[i]->pushBack({time_stamp, parser_state[i]});
    }
  }

  return true;
}

void RlogMessageParser::selectDBCDialog() {
  if (can_dialog_needed)
  {
    QStringList dbc_items;
    dbc_items.append("");
    for (std::string dbc_name : get_dbc_names()) {
      dbc_items.append(QString::fromStdString(dbc_name));
    }
    dbc_items.sort(Qt::CaseInsensitive);

    bool dbc_selected;
    QString selected_str = QInputDialog::getItem(
      nullptr, QObject::tr("Select DBC"), QObject::tr("Parse CAN using DBC:"), dbc_items, 0, false, &dbc_selected);
    if (dbc_selected && !selected_str.isEmpty()) {
      can_dialog_needed = !loadDBC(selected_str.toStdString());
    }
  }
}
