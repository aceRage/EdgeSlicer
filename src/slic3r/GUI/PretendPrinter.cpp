#include "PretendPrinter.hpp"

#include <algorithm>
#include <utility>

namespace Slic3r { namespace GUI { namespace PretendPrinter {

using nlohmann::json;

namespace {

// An H3C (N10) with the AMS 3H attached: print.ams, print.vir_slot and part of print.device from a
// real push_status, with every serial, tag, uuid and name replaced by a fake value. The AMS 3H is
// unit "32", info "240002006" (type 6 in bits 0..3, extruder 0 in bits 8..11), nine trays with
// slots 1-4 loaded: ams_exist_bits bit 13 and tray_exist_bits bits 28..31, past a 32-bit long. Its
// humidity and temperature are only in zone_info, not on the unit. One extruder (snow 0x2001 = AMS
// 0x20 slot 1) and nine rack nozzles (ids 0x10..0x18).
const char* const H3C_MASKED_PRINT = R"JSON(
{"ams":{"ams":[{"dry_info":"1","id":"32","info":"240002006","tray":[{"bed_temp":"0","bed_temp_type":"0",
"cali_idx":-1,"cols":["000000FF"],"ctype":2,"drying_temp":"0","drying_time":"0","id":"0","ins_cyc":3,
"nozzle_temp_max":"240","nozzle_temp_min":"190","print_status":0,"remain":-1,"remain_g":-1,"state":27,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"000000FF","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"GFA00","tray_sub_brands":"","tray_type":"PLA",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["DE4343FF"],"ctype":2,"drying_temp":"0","drying_time":"0","id":"1","ins_cyc":4,
"nozzle_temp_max":"240","nozzle_temp_min":"190","print_status":0,"remain":-1,"remain_g":-1,"state":27,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"DE4343FF","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"GFA00","tray_sub_brands":"","tray_type":"PLA",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"2","ins_cyc":1,"nozzle_temp_max":"0",
"nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":27,"tag_uid":"0000000000000000",
"total_len":330000,"tray_color":"00000000","tray_diameter":"1.75","tray_id_name":"FAKE-00","tray_info_idx":"",
"tray_sub_brands":"","tray_type":"","tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"3","ins_cyc":3,"nozzle_temp_max":"0",
"nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":27,"tag_uid":"0000000000000000",
"total_len":330000,"tray_color":"00000000","tray_diameter":"1.75","tray_id_name":"FAKE-00","tray_info_idx":"",
"tray_sub_brands":"","tray_type":"","tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"id":"4","print_status":0,"state":160},{"id":"5",
"print_status":0,"state":160},{"id":"6","print_status":0,"state":160},{"id":"7","print_status":0,"state":160},
{"id":"8","print_status":0,"state":160}],"zone_info":[{"dry_setting":{"dry_duration":-1,"dry_filament":"",
"dry_temperature":-1},"dry_sf_reason":[],"dry_time":0,"humidity":"1","humidity_raw":"50","info":"240002006",
"temp":"25.7","zone_dry_info":"1","zone_id":0,"zone_slots":[5,7]},{"dry_setting":{"dry_duration":-1,
"dry_filament":"","dry_temperature":-1},"dry_sf_reason":[],"dry_time":0,"humidity":"1","humidity_raw":"47",
"info":"240002006","temp":"25.2","zone_dry_info":"0","zone_id":1,"zone_slots":[0,1,2,3,4,6,8]}]}],
"ams_exist_bits":"2000","ams_exist_bits_raw":"2000","cali_id":255,"cali_stat":0,"cfs":[2,10,5,7,16],
"cfs_m":[[2,10,5,7],[2,10,5,7,16]],"csl":[8192,8193],"insert_flag":true,"power_on_flag":false,"stat":0,
"tray_exist_bits":"f0000000","tray_hall_out_bits":"f0000000","tray_is_bbl_bits":"f0000000","tray_now":"255",
"tray_pre":"255","tray_read_done_bits":"f0000000","tray_reading_bits":"0","tray_tar":"1","unbind_ams_stat":0,
"version":9340},"device":{"bed":{"info":{"temp":26},"state":0},"bed_temp":26,"ctc":{"info":{"temp":24},
"state":0},"extruder":{"info":[{"hnow":0,"hpre":0,"htar":0,"id":0,"info":1547,"snow":8193,"spre":8193,
"star":8193,"stat":393984,"temp":27,"z_bias":0.0}],"state":1},"holder":{"info":1,"info2":16355,"job":0,
"pos":2,"stat":0,"step":[0]},"nozzle":{"exist":33488896,"hc":511,"info":[{"addr_id":0,"base_type":0,
"bind_ams":[],"c_t":1,"color_m":"000000FF","diameter":0.4,"fila_id":"GFA00","id":16,"p_t":0,"rfid":6,
"sn":"FAKESN00000000","snow":8192,"stat":161,"temp":27,"tm":350,"type":"HS01","wear":0.0},{"addr_id":1,
"base_type":0,"c_t":1,"color_m":"DE4343FF","diameter":0.4,"fila_id":"GFA00","id":17,"p_t":0,"rfid":6,
"sn":"FAKESN00000000","snow":8193,"stat":161,"temp":27,"tm":350,"type":"HS01","wear":0.0},{"addr_id":2,
"base_type":0,"c_t":0,"color_m":"00000000","diameter":0.4,"fila_id":"","id":18,"p_t":0,"rfid":0,
"sn":"FAKESN00000000","snow":65023,"stat":1,"temp":26,"tm":350,"type":"HS01","wear":0.0},{"addr_id":3,
"base_type":0,"c_t":0,"color_m":"00000000","diameter":0.4,"fila_id":"","id":19,"p_t":0,"rfid":0,
"sn":"FAKESN00000000","snow":64767,"stat":1,"temp":26,"tm":350,"type":"HS01","wear":0.0},{"addr_id":4,
"base_type":0,"c_t":1,"color_m":"00000000","diameter":0.4,"fila_id":"","id":20,"p_t":2016,"rfid":0,
"sn":"FAKESN00000000","snow":64511,"stat":1,"temp":27,"tm":350,"type":"HS01","wear":0.0},{"addr_id":5,
"base_type":0,"c_t":0,"color_m":"00000000","diameter":0.4,"fila_id":"","id":21,"p_t":0,"rfid":0,
"sn":"FAKESN00000000","snow":64255,"stat":1,"temp":26,"tm":350,"type":"HS01","wear":0.0},{"addr_id":6,
"base_type":0,"c_t":0,"color_m":"00000000","diameter":0.4,"fila_id":"","id":22,"p_t":0,"rfid":0,
"sn":"FAKESN00000000","snow":63999,"stat":1,"temp":26,"tm":350,"type":"HS01","wear":0.0},{"addr_id":7,
"base_type":1,"c_t":0,"color_m":"00000000","diameter":0.4,"fila_id":"","id":23,"p_t":0,"rfid":0,
"sn":"FAKESN00000000","snow":63488,"stat":1,"temp":26,"tm":350,"type":"HT01","wear":0.0},{"addr_id":8,
"base_type":0,"c_t":0,"color_m":"00000000","diameter":0.4,"fila_id":"","id":24,"p_t":0,"rfid":0,
"sn":"FAKESN00000000","snow":63487,"stat":1,"temp":26,"tm":350,"type":"HS01","wear":0.0}],"refresh_list":[],
"src_id":255,"state":4096,"tar_id":255},"storage":[{"name":"sdcard","total":"120112000","used":"64"}],
"type":1},"vir_slot":[{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,"cols":["00000000"],"ctype":0,
"drying_temp":"0","drying_time":"0","id":"247","ins_cyc":1,"nozzle_temp_max":"0","nozzle_temp_min":"0",
"print_status":0,"remain":-1,"remain_g":-1,"state":1,"tag_uid":"0000000000000000","total_len":330000,
"tray_color":"00000000","tray_diameter":"1.75","tray_id_name":"FAKE-00","tray_info_idx":"",
"tray_sub_brands":"","tray_type":"","tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"248","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"249","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"250","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"251","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"252","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"253","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"254","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"},{"bed_temp":"0","bed_temp_type":"0","cali_idx":-1,
"cols":["00000000"],"ctype":0,"drying_temp":"0","drying_time":"0","id":"255","ins_cyc":1,
"nozzle_temp_max":"0","nozzle_temp_min":"0","print_status":0,"remain":-1,"remain_g":-1,"state":1,
"tag_uid":"0000000000000000","total_len":330000,"tray_color":"00000000","tray_diameter":"1.75",
"tray_id_name":"FAKE-00","tray_info_idx":"","tray_sub_brands":"","tray_type":"",
"tray_uuid":"00000000000000000000000000000000","tray_weight":"-1",
"xcam_info":"00000000000000000000000000000000"}]}
)JSON";

// A made-up H2D push: an AMS 2 Pro and an AMS on the right (main) extruder, an AMS HT drying on
// the left (deputy) one, both external spools, the left extruder loaded from the HT and the right
// one from A2. Only fields the parser reads.
const char* const H2D_MADE_UP_PUSH = R"({"print":{
  "command":"push_status","msg":0,"sequence_id":"1",
  "cfg":"0","fun":"0","aux":"0","stat":"0","fun2":"20",
  "device":{"extruder":{"state":2,"info":[
     {"id":0,"info":2,"temp":14418140,"snow":1,"spre":65535,"star":65535,"hnow":0,"htar":0,"stat":0},
     {"id":1,"info":2,"temp":14418140,"snow":32768,"spre":65535,"star":65535,"hnow":1,"htar":1,"stat":0}]}},
  "ams":{"ams_exist_bits":"13","tray_exist_bits":"100FE","tray_is_bbl_bits":"100FE","tray_read_done_bits":"100FE",
    "tray_now":"1","tray_tar":"255","version":3,
    "ams":[
      {"id":"0","info":"3","humidity":"4","humidity_raw":"20","temp":"25.5","dry_time":0,"tray":[
        {"id":"0"},
        {"id":"1","tray_type":"PLA","tray_info_idx":"GFA00","tray_color":"00AE42FF","tag_uid":"1234567890ABCDEF","remain":80},
        {"id":"2","tray_type":"PLA","tray_info_idx":"GFA00","tray_color":"56B7E6FF","tag_uid":"1234567890ABCDEF","remain":60},
        {"id":"3","tray_type":"PLA","tray_info_idx":"GFA00","tray_color":"F4EE2AFF","tag_uid":"1234567890ABCDEF","remain":40}]},
      {"id":"1","info":"1","humidity":"3","temp":"24.0","dry_time":0,"tray":[
        {"id":"0","tray_type":"PETG","tray_info_idx":"GFG00","tray_color":"000000FF","tag_uid":"0000000000000000"},
        {"id":"1","tray_type":"PETG","tray_info_idx":"GFG00","tray_color":"FFFFFFFF","tag_uid":"0000000000000000"},
        {"id":"2","tray_type":"ABS","tray_info_idx":"GFB00","tray_color":"C12E1FFF","tag_uid":"0000000000000000"},
        {"id":"3","tray_type":"TPU","tray_info_idx":"GFU01","tray_color":"8E9089FF","tag_uid":"0000000000000000"}]},
      {"id":"128","info":"840124","humidity":"4","humidity_raw":"21","temp":"44.0","dry_time":615,
       "dry_setting":{"dry_filament":"PLA","dry_temperature":45,"dry_duration":24},"dry_sf_reason":[6],"tray":[
        {"id":"0","tray_type":"PLA","tray_info_idx":"GFA00","tray_color":"E0201DFF","tag_uid":"1234567890ABCDEF"}]}
    ]},
  "vir_slot":[
    {"id":"254","tray_type":"","tray_color":"00000000"},
    {"id":"255","tray_type":"PETG","tray_info_idx":"GFG00","tray_color":"FFFFFFFF"}]
}})";

// Made up: an X1 Carbon with one AMS. Slots 1 and 2 hold Bambu spools (a tag), slot 3 another brand's, slot 4 is
// empty, and a PETG spool hangs outside.
const char* const X1C_MADE_UP_PRINT = R"({
  "ams":{"ams_exist_bits":"1","tray_exist_bits":"7","tray_is_bbl_bits":"3","tray_read_done_bits":"7",
    "tray_now":"255","tray_tar":"255","version":3,
    "ams":[
      {"id":"0","info":"1","humidity":"4","temp":"25.0","dry_time":0,"tray":[
        {"id":"0","tray_type":"PLA","tray_sub_brands":"PLA Basic","tray_info_idx":"GFA00","tray_color":"FFFFFFFF",
         "tag_uid":"1234567890ABCDEF","nozzle_temp_min":"190","nozzle_temp_max":"230","remain":80},
        {"id":"1","tray_type":"PLA","tray_sub_brands":"PLA Basic","tray_info_idx":"GFA00","tray_color":"000000FF",
         "tag_uid":"1234567890ABCDEF","nozzle_temp_min":"190","nozzle_temp_max":"230","remain":45},
        {"id":"2","tray_type":"PETG","tray_info_idx":"GFG99","tray_color":"FF6A13FF",
         "tag_uid":"0000000000000000","nozzle_temp_min":"220","nozzle_temp_max":"260","remain":-1},
        {"id":"3"}]}
    ]},
  "vt_tray":{"id":"254","tray_type":"PETG","tray_info_idx":"GFG99","tray_color":"2850E0FF",
    "tag_uid":"0000000000000000","nozzle_temp_min":"220","nozzle_temp_max":"260","remain":0}
})";

// Made up: an A1 with an AMS lite (type 2). Slots 1 and 3 hold Bambu spools, slot 2 another brand's, slot 4 is empty.
const char* const A1_MADE_UP_PRINT = R"({
  "ams":{"ams_exist_bits":"1","tray_exist_bits":"7","tray_is_bbl_bits":"5","tray_read_done_bits":"7",
    "tray_now":"255","tray_tar":"255","version":3,
    "ams":[
      {"id":"0","info":"2","humidity":"5","temp":"0.0","dry_time":0,"tray":[
        {"id":"0","tray_type":"PLA","tray_sub_brands":"PLA Matte","tray_info_idx":"GFA01","tray_color":"FFFFFFFF",
         "tag_uid":"1234567890ABCDEF","nozzle_temp_min":"190","nozzle_temp_max":"230","remain":70},
        {"id":"1","tray_type":"PETG","tray_info_idx":"GFG99","tray_color":"0A2CA5FF",
         "tag_uid":"0000000000000000","nozzle_temp_min":"220","nozzle_temp_max":"260","remain":-1},
        {"id":"2","tray_type":"PLA","tray_sub_brands":"PLA Basic","tray_info_idx":"GFA00","tray_color":"C12E1FFF",
         "tag_uid":"1234567890ABCDEF","nozzle_temp_min":"190","nozzle_temp_max":"230","remain":25},
        {"id":"3"}]}
    ]},
  "vt_tray":{"id":"254","tray_type":"","tray_info_idx":"","tray_color":"00000000","tag_uid":"0000000000000000"}
})";

// What every sample says besides its AMS: idle, cold, 0.4 mm nozzle, an SD card. Made up.
const char* const IDLE_PRINT = R"({
  "gcode_state":"IDLE","mc_percent":0,"mc_remaining_time":0,"print_error":0,"subtask_name":"","print_type":"local",
  "nozzle_temper":25.0,"nozzle_target_temper":0.0,"bed_temper":25.0,"bed_target_temper":0.0,"chamber_temper":25.0,
  "nozzle_diameter":"0.4","nozzle_type":"hardened_steel","sdcard":true,"home_flag":256
})";

// The H2D push has no nozzles, which the Device tab lists.
const char* const H2D_NOZZLES = R"({"device":{"nozzle":{"exist":3,"state":0,"info":[
  {"id":0,"type":"HS00","diameter":0.4,"stat":0,"wear":0},
  {"id":1,"type":"HS00","diameter":0.4,"stat":0,"wear":0}]}}})";

std::string id_text(const json& entry)
{
    const json& id = entry["id"];
    return id.is_string() ? id.get<std::string>() : id.dump();
}

bool list_of_ids(const json& list)
{
    return list.is_array() && !list.empty() &&
           std::all_of(list.begin(), list.end(), [](const json& e) { return e.is_object() && e.contains("id"); });
}

// Takes links out of `value`; `path` names them in `dropped`.
void drop_links(json& value, const std::string& path, std::vector<std::string>& dropped)
{
    if (value.is_object()) {
        std::vector<std::string> gone;
        for (auto it = value.begin(); it != value.end(); ++it) {
            const std::string here = path + "." + it.key();
            if (it->is_string() && it->get_ref<const std::string&>().find("://") != std::string::npos)
                gone.push_back(it.key());
            else
                drop_links(*it, here, dropped);
        }
        for (const std::string& key : gone) {
            value.erase(key);
            dropped.push_back(path + "." + key);
        }
    } else if (value.is_array()) {
        for (std::size_t i = value.size(); i-- > 0;) {
            const std::string here = path + "[" + std::to_string(i) + "]";
            if (value[i].is_string() && value[i].get_ref<const std::string&>().find("://") != std::string::npos) {
                value.erase(i);
                dropped.push_back(here);
            } else
                drop_links(value[i], here, dropped);
        }
    }
}

// The fields of a command worth reading and safe to show. No links, no serial numbers, no codes, no names of files.
const char* const DETAIL_KEYS[] = {"ams_id",          "slot_id",         "tray_id",   "tray_info_idx", "tray_color", "tray_type",
                                   "nozzle_temp_min", "nozzle_temp_max", "target",    "curr_temp",     "tar_temp",   "extruder_id",
                                   "cali_idx",        "k_value",         "led_node",  "led_mode",      "control",    "fan_index",
                                   "speed",           "temp",            "duration",  "filament",      "nozzle_diameter",
                                   "ctt_val",         "option"};
constexpr std::size_t MAX_DETAIL_TEXT = 40;

} // namespace

const std::vector<Sample>& samples()
{
    static const std::vector<Sample> list = {
        {"x1c", "BL-P001", "PRETEND-X1C-0001", "Pretend X1 Carbon", "192.0.2.11", "made up: one AMS, an external spool"},
        {"a1", "N2S", "PRETEND-A1-0001", "Pretend A1", "192.0.2.14",
         "made up: an AMS lite, its bed moves front to back, no chamber and no auxiliary fan"},
        {"h2d", "O1D", "PRETEND-H2D-0001", "Pretend H2D", "192.0.2.12",
         "made up: an AMS 2 Pro and an AMS on the right extruder, an AMS HT on the left one, both external spools"},
        {"h3c", "N10", "PRETEND-H3C-0001", "Pretend H3C", "192.0.2.13",
         "a real report's AMS, spool holders and nozzle rack with every serial, tag and name replaced; the rest made up: an "
         "AMS 3H with nine slots, 1 to 4 loaded"},
    };
    return list;
}

const Sample* find_sample(const std::string& key)
{
    for (const Sample& s : samples())
        if (key == s.key)
            return &s;
    return nullptr;
}

const char* h3c_masked_print() { return H3C_MASKED_PRINT; }
const char* h2d_made_up_push() { return H2D_MADE_UP_PUSH; }

json sample_report(const Sample& sample)
{
    const std::string key   = sample.key;
    json              print = json::parse(IDLE_PRINT);
    if (key == "h2d") {
        merge_report(print, json::parse(H2D_MADE_UP_PUSH)["print"]);
        merge_report(print, json::parse(H2D_NOZZLES));
        print["aux"] = "1000"; // bits 12 and 13: an SD card, normal
    } else if (key == "h3c") {
        merge_report(print, json::parse(H3C_MASKED_PRINT));
        // The flag strings are not in the recording: empty, but for the SD card as above.
        print["cfg"] = print["fun"] = print["stat"] = "";
        print["aux"]                                = "1000";
    } else
        merge_report(print, json::parse(key == "a1" ? A1_MADE_UP_PRINT : X1C_MADE_UP_PRINT));
    print["command"]     = "push_status";
    print["msg"]         = 0;
    print["sequence_id"] = "1";
    return json{{"print", std::move(print)}};
}

json sample_version(const Sample& sample)
{
    return json{{"info",
                 {{"command", "get_version"},
                  {"sequence_id", "1"},
                  {"result", "success"},
                  {"module", json::array({{{"name", "ota"}, {"hw_ver", "OTA"}, {"sw_ver", "99.00.00.00"}, {"sn", sample.dev_id}}})}}}};
}

ReportCheck check_report(const json& report)
{
    ReportCheck out;
    if (!report.is_object() || report.size() != 1 || !report.contains("print") || !report["print"].is_object()) {
        out.why = "A report is {\"print\": {...}} and nothing else, as a printer's push_status";
        return out;
    }
    const json& print = report["print"];
    if (print.contains("command") && (!print["command"].is_string() || print["command"].get<std::string>() != "push_status")) {
        out.why = "print.command is push_status or left out: a pretend printer reports, it does not answer commands";
        return out;
    }
    std::string text;
    try {
        text = report.dump();
    } catch (const std::exception&) {
        out.why = "The report holds text that is not UTF-8";
        return out;
    }
    if (text.size() > MAX_REPORT_BYTES) {
        out.why = "The report is larger than " + std::to_string(MAX_REPORT_BYTES / 1024) + " KB";
        return out;
    }
    out.report = report;
    json& p    = out.report["print"];
    // Set by what feeds the report on.
    p.erase("command");
    p.erase("msg");
    p.erase("sequence_id");
    // The addresses the camera falls back to.
    if (p.erase("net") > 0)
        out.dropped.push_back("print.net");
    if (p.contains("ipcam") && p["ipcam"].is_object() && p["ipcam"].erase("rtsp_url") > 0)
        out.dropped.push_back("print.ipcam.rtsp_url");
    drop_links(p, "print", out.dropped);
    out.ok = true;
    return out;
}

void merge_report(json& base, const json& patch)
{
    if (base.is_object() && patch.is_object()) {
        for (auto it = patch.begin(); it != patch.end(); ++it) {
            if (base.contains(it.key()))
                merge_report(base[it.key()], *it);
            else
                base[it.key()] = *it;
        }
        return;
    }
    if (list_of_ids(base) && list_of_ids(patch)) {
        for (const json& entry : patch) {
            const std::string id    = id_text(entry);
            const auto        there = std::find_if(base.begin(), base.end(), [&id](const json& e) { return id_text(e) == id; });
            if (there != base.end())
                merge_report(*there, entry);
            else
                base.push_back(entry);
        }
        return;
    }
    base = patch;
}

std::string CommandLog::note(const std::string& payload, bool secured)
{
    std::string kind   = "(unnamed command)";
    json        detail = json::object();
    const json  sent   = json::parse(payload, nullptr, false);
    if (sent.is_object())
        for (auto it = sent.begin(); it != sent.end(); ++it) {
            if (!it->is_object() || !it->contains("command") || !(*it)["command"].is_string())
                continue;
            const std::string command = (*it)["command"].get<std::string>();
            kind                      = it.key() + "/" + command;
            for (const char* key : DETAIL_KEYS) {
                if (!it->contains(key))
                    continue;
                const json& value = (*it)[key];
                if (value.is_number() || value.is_boolean() ||
                    (value.is_string() && value.get_ref<const std::string&>().size() <= MAX_DETAIL_TEXT))
                    detail[key] = value;
            }
            // Heating, fans and moves go out as G-code: the line says which. A speed is its level, 1 to 4.
            if ((command == "gcode_line" || command == "print_speed") && it->contains("param") && (*it)["param"].is_string())
                detail["param"] = (*it)["param"].get<std::string>().substr(0, 80);
            break;
        }

    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_total;
    auto found = std::find_if(m_commands.begin(), m_commands.end(), [&kind](const Command& c) { return c.kind == kind; });
    if (found == m_commands.end()) {
        if (m_commands.size() >= MAX_KINDS)
            m_commands.erase(std::min_element(m_commands.begin(), m_commands.end(),
                                              [](const Command& a, const Command& b) { return a.last < b.last; }));
        m_commands.push_back(Command{kind});
        found = std::prev(m_commands.end());
    }
    ++found->count;
    found->last    = m_total;
    found->secured = secured;
    found->detail  = detail;
    if (m_recent.size() >= MAX_RECENT)
        m_recent.erase(m_recent.begin());
    m_recent.push_back(Noted{m_total, kind, std::move(detail)});
    return kind;
}

std::vector<Command> CommandLog::list() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<Command>        out = m_commands;
    std::sort(out.begin(), out.end(), [](const Command& a, const Command& b) { return a.last > b.last; });
    return out;
}

std::vector<Noted> CommandLog::recent() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::vector<Noted>(m_recent.rbegin(), m_recent.rend());
}

int CommandLog::total() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_total;
}

void CommandLog::clear()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_commands.clear();
    m_recent.clear();
    m_total = 0;
}

CommandLog& command_log()
{
    static CommandLog log;
    return log;
}

ControlRefusal control_refusal(bool test_mode, const void* pretend, const void* selected, const void* shown)
{
    if (!test_mode)
        return {"not_test_mode", "The Device tab's controls give a printer its command at once: they are worked in agent test mode only"};
    if (pretend == nullptr || selected != pretend)
        return {"not_pretend_printer", "The Device tab's controls are worked only while the pretend printer is selected: "
                                       "pretend_printer_load first"};
    if (shown != pretend)
        return {"not_pretend_printer", "The Device tab does not show the pretend printer yet: it follows within a second"};
    return {};
}

}}} // namespace Slic3r::GUI::PretendPrinter
