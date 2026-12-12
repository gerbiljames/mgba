--[[
Connector that lets mGBA talk to Archipelago's BizHawk Client.

Based on Zunawe's beta mGBA connector (https://github.com/Zunawe/bhc-substitutes),
adapted for the 3DS build of mGBA: listens on all interfaces so a PC on the
same network can connect, and tolerates the packet splitting and stalls of
Wi-Fi. Works on Lua 5.1.

Put this file at sdmc:/mgba/scripts/autoload.lua, next to json.lua and
base64.lua from Archipelago's data/lua/ folder.
]]

local SCRIPT_VERSION = 1
local DEBUG = false

--[[
Copyright (c) 2023-2024 Zunawe

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
]]

local base64 = require("base64")
local json = require("json")

local SOCKET_PORT_FIRST = 43055
local SOCKET_PORT_RANGE_SIZE = 5
local SOCKET_PORT_LAST = SOCKET_PORT_FIRST + SOCKET_PORT_RANGE_SIZE - 1
local CLIENT_TIMEOUT = 5

local server = nil
local client = nil
local recv_buffer = ""
local last_activity = nil

local locked = false
local platform = nil
local memory_domains = nil

request_handlers = {
    ["PING"] = function (req)
        return {
            ["type"] = "PONG",
        }
    end,

    ["SYSTEM"] = function (req)
        local res = {
            ["type"] = "SYSTEM_RESPONSE",
        }

        if emu:platform() == C.PLATFORM.GB then
            if emu.memory.cart0:read8(0x143) == 0xC0 then
                res["value"] = "GBC"
            else
                res["value"] = "GB"
            end
        elseif emu:platform() == C.PLATFORM.GBA then
            res["value"] = "GBA"
        end

        return res
    end,

    ["PREFERRED_CORES"] = function (req)
        return {
            ["type"] = "PREFERRED_CORES_RESPONSE",
            ["value"] = {},
        }
    end,

    ["HASH"] = function (req)
        local b1, b2, b3, b4 = emu:checksum(C.CHECKSUM.CRC32):byte(1, 4)

        return {
            ["type"] = "HASH_RESPONSE",
            ["value"] = string.format("%02x%02x%02x%02x", b1, b2, b3, b4),
        }
    end,

    ["MEMORY_SIZE"] = function (req)
        return {
            ["type"] = "MEMORY_SIZE_RESPONSE",
            ["value"] = memory_domains[req["domain"]]:size(),
        }
    end,

    ["GUARD"] = function (req)
        local expected_data = base64.decode(req["expected_data"])
        local s = memory_domains[req["domain"]]:readRange(req["address"], #expected_data)

        local data_is_validated = #s == #expected_data
        for i = 1, #s do
            if s:byte(i) ~= expected_data[i] then
                data_is_validated = false
                break
            end
        end

        return {
            ["type"] = "GUARD_RESPONSE",
            ["address"] = req["address"],
            ["value"] = data_is_validated,
        }
    end,

    ["LOCK"] = function (req)
        locked = true

        return {
            ["type"] = "LOCKED",
        }
    end,

    ["UNLOCK"] = function (req)
        locked = false

        return {
            ["type"] = "UNLOCKED",
        }
    end,

    ["READ"] = function (req)
        local s = memory_domains[req["domain"]]:readRange(req["address"], req["size"])
        local d = {}
        for i = 1, #s do
            d[i] = s:byte(i)
        end

        return {
            ["type"] = "READ_RESPONSE",
            ["value"] = base64.encode(d),
        }
    end,

    ["WRITE"] = function (req)
        local domain = memory_domains[req["domain"]]
        for i, byte in ipairs(base64.decode(req["value"])) do
            domain:write8(req["address"] + (i - 1), byte)
        end

        return {
            ["type"] = "WRITE_RESPONSE",
        }
    end,

    ["DISPLAY_MESSAGE"] = function (req)
        console:log(req["message"])

        return {
            ["type"] = "DISPLAY_MESSAGE_RESPONSE",
        }
    end,

    ["default"] = function (req)
        return {
            ["type"] = "ERROR",
            ["err"] = "Unknown command: "..tostring(req["type"]),
        }
    end,
}

function process_request(req)
    if request_handlers[req["type"]] then
        local success, res = pcall(request_handlers[req["type"]], req)

        if not success then
            res = {
                ["type"] = "ERROR",
                ["err"] = tostring(res),
            }
        end

        return res
    else
        return request_handlers["default"](req)
    end
end

function drop_client(reason)
    if client then
        client:close()
    end
    client = nil
    recv_buffer = ""
    last_activity = nil
    locked = false
    console:log(reason)
end

function send_all(data)
    local i = 1
    local started = os.time()
    while client and i <= #data do
        local sent, err = client:send(data, i)
        if sent then
            i = sent + 1
        elseif err ~= socket.ERRORS.AGAIN then
            drop_client("Send failed: "..tostring(err))
            return
        elseif os.time() - started > CLIENT_TIMEOUT then
            drop_client("Send timed out")
            return
        end
    end
end

function handle_line(line)
    if DEBUG then
        console:log("Received: "..line)
    end

    if line == "VERSION" then
        send_all(tostring(SCRIPT_VERSION).."\n")
        return
    end

    local ok, data = pcall(json.decode, line)
    if not ok or type(data) ~= "table" then
        drop_client("Malformed request: "..tostring(data))
        return
    end

    local res = {}
    local failed_guard_response = nil
    for i, req in ipairs(data) do
        if failed_guard_response ~= nil then
            res[i] = failed_guard_response
        else
            res[i] = process_request(req)
            if res[i]["type"] == "GUARD_RESPONSE" and not res[i]["value"] then
                failed_guard_response = res[i]
            end
        end
    end

    local out = json.encode(res)
    if DEBUG then
        console:log("Response: "..out)
    end
    send_all(out.."\n")
end

function received()
    if not client then return end

    -- Readable with no data means the peer closed; older mGBA reports that as AGAIN
    local got_data = false
    while true do
        local piece, err = client:receive(1024)
        if piece then
            recv_buffer = recv_buffer..piece
            got_data = true
        elseif err == socket.ERRORS.AGAIN and got_data then
            break
        else
            drop_client("Client disconnected: "..tostring(err))
            return
        end
    end

    last_activity = os.time()

    while client do
        local newline = string.find(recv_buffer, "\n", 1, true)
        if not newline then break end
        local line = string.sub(recv_buffer, 1, newline - 1)
        recv_buffer = string.sub(recv_buffer, newline + 1)
        if #line > 0 then
            handle_line(line)
        end
    end
end

function on_socket_error(_, err)
    drop_client("Client disconnected: "..tostring(err))
end

function accept()
    console:log("")  -- Black Magic: Printing something here allows recovery from a timeout due to last_activity.
                     -- Removing this causes a timeout to be unrecoverable. The client never appears to connect.

    if client == nil then
        local new_client, err = server:accept()
        if not new_client then
            console:error(tostring(err))
            return
        end
        client = new_client
        recv_buffer = ""
        last_activity = os.time()
        console:log("Connected")

        client:add("received", received)
        client:add("error", on_socket_error)

        server:close()
        server = nil
    end
end

function tick()
    if platform ~= emu:platform() then
        platform = emu:platform()

        if platform == C.PLATFORM.GB then
            memory_domains = {
                ["ROM"] = emu.memory.cart0,
                ["VRAM"] = emu.memory.vram,
                ["SRAM"] = emu.memory.sram,
                ["CartRAM"] = emu.memory.sram,
                ["WRAM"] = emu.memory.wram,
                ["OAM"] = emu.memory.oam,
                ["IO"] = emu.memory.io,
                ["HRAM"] = emu.memory.hram,
                ["System Bus"] = emu
            }
        else
            memory_domains = {
                ["BIOS"] = emu.memory.bios,
                ["ROM"] = emu.memory.cart0,
                ["EWRAM"] = emu.memory.wram,
                ["IWRAM"] = emu.memory.iwram,
                ["VRAM"] = emu.memory.vram,
                ["OAM"] = emu.memory.oam,
                ["Combined WRAM"] = emu.memory.wram,
                ["System Bus"] = emu,
            }
        end
    end

    if client == nil then
        if server == nil then
            create_server()
        end
        return
    end

    if last_activity ~= nil and os.time() - last_activity > CLIENT_TIMEOUT then
        drop_client("Client timed out")
        return
    end

    while locked and client do
        client:poll()
        if last_activity ~= nil and os.time() - last_activity > CLIENT_TIMEOUT then
            drop_client("Client timed out while locked")
        end
    end
end

function create_server()
    local result, err

    server, err = socket.tcp()
    if not server then
        console:error(tostring(err))
        return
    end

    local port = SOCKET_PORT_FIRST
    while result == nil and port <= SOCKET_PORT_LAST do
        result, err = server:bind(nil, port)
        if result == nil then
            port = port + 1
        end
    end
    if result == nil then
        console:error("Could not bind any port: "..tostring(err))
        server:close()
        server = nil
        return
    end

    result, err = server:listen(0)
    if not result then
        console:error(tostring(err))
    end

    console:log("Waiting for client on port "..port.."...")

    server:add("received", accept)
end

callbacks:add("frame", tick)
