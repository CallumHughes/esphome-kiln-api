import esphome.config_validation as cv
import esphome.codegen as cg
from esphome.const import CONF_ID
from esphome.components.web_server_base import CONF_WEB_SERVER_BASE_ID
from esphome.components import web_server
from esphome.components import web_server_base
from esphome.components.pid import climate
from esphome.components import time as time_

AUTO_LOAD = ["web_server_base", "pid"]

CONF_TIME_ID = "time_id"

kiln_api_ns = cg.esphome_ns.namespace("kiln_api")
KilnApiHandler = kiln_api_ns.class_("KilnApi", cg.Component)

CONFIG_SCHEMA = cv.All(
    # 2026.7.0 is the first release where web_server_idf hands application/json
    # POST bodies to handleBody() (esphome#17433); before that, the schedule
    # endpoint would never see the request body.
    cv.require_esphome_version(2026, 7, 0),
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(KilnApiHandler),
            cv.GenerateID(CONF_WEB_SERVER_BASE_ID): cv.use_id(
                web_server_base.WebServerBase
            ),
            cv.GenerateID("kiln"): cv.use_id(
                climate.PIDClimate
            ),
            cv.Required(CONF_TIME_ID): cv.use_id(
                time_.RealTimeClock
            ),
        },
    ).extend(cv.COMPONENT_SCHEMA),
)


async def to_code(config):
    web_base = await cg.get_variable(config[CONF_WEB_SERVER_BASE_ID])
    climate = await cg.get_variable(config["kiln"])
    time = await cg.get_variable(config[CONF_TIME_ID])

    var = cg.new_Pvariable(config[CONF_ID], web_base, climate, time)
    await cg.register_component(var, config)
