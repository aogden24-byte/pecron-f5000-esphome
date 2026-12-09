"""Pecron F5000 BLE -> local-TCP gateway (external component).

Subscribes to the station over BLE with an INDICATE CCCD (the thing
bleak-on-Linux can't do), pulls the full TTLV status, and re-serves it on a
local TCP port in the Pecron local protocol so the Pecron Plus Home Assistant
integration reads it over its Wi-Fi transport.
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import ble_client
from esphome.const import CONF_ID

AUTO_LOAD = ["esp32_ble_tracker"]
DEPENDENCIES = ["ble_client", "wifi"]
CODEOWNERS = ["@aogden24-byte"]

pecron_gateway_ns = cg.esphome_ns.namespace("pecron_gateway")
PecronGateway = pecron_gateway_ns.class_(
    "PecronGateway", cg.Component, ble_client.BLEClientNode
)

CONF_AUTH_KEY = "auth_key"
CONF_TCP_PORT = "tcp_port"
CONF_READ_INTERVAL = "read_interval"


def _auth_key(value):
    value = cv.string_strict(value).strip().lower()
    if len(value) != 32 or any(c not in "0123456789abcdef" for c in value):
        raise cv.Invalid("auth_key must be 32 hex chars (16 bytes)")
    return value


CONFIG_SCHEMA = (
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(PecronGateway),
            cv.Required(CONF_AUTH_KEY): _auth_key,
            cv.Optional(CONF_TCP_PORT, default=6607): cv.port,
            cv.Optional(
                CONF_READ_INTERVAL, default="20s"
            ): cv.positive_time_period_milliseconds,
        }
    )
    .extend(ble_client.BLE_CLIENT_SCHEMA)
    .extend(cv.COMPONENT_SCHEMA)
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await ble_client.register_ble_node(var, config)
    cg.add(var.set_auth_key_hex(config[CONF_AUTH_KEY]))
    cg.add(var.set_tcp_port(config[CONF_TCP_PORT]))
    cg.add(var.set_read_interval(config[CONF_READ_INTERVAL]))
