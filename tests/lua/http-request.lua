--   Copyright (C) 2026 PCSX-Redux authors
--
--   This program is free software; you can redistribute it and/or modify
--   it under the terms of the GNU General Public License as published by
--   the Free Software Foundation; either version 2 of the License, or
--   (at your option) any later version.
--
--   This program is distributed in the hope that it will be useful,
--   but WITHOUT ANY WARRANTY; without even the implied warranty of
--   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
--   GNU General Public License for more details.
--
--   You should have received a copy of the GNU General Public License
--   along with this program; if not, write to the
--   Free Software Foundation, Inc.,
--   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
local lu = require 'luaunit'
local ffi = require 'ffi'

-- Needs -webserver, and its port in FREE_PORT (see tests/pcsxrunner/lua.cc).
local base = string.format('http://127.0.0.1:%d/api/v1/lua/', FREE_PORT or 18197)

local passes = 0
local function eq(actual, expected, msg)
    lu.assertEquals(actual, expected, msg)
    passes = passes + 1
end

-- Echoes what the server saw about the request, as plain text.
PCSX.WebServer.Handlers['httpreq-info'] = function(request)
    local form = {}
    for k, v in pairs(request.form) do table.insert(form, k .. '=' .. table.concat(v, ',')) end
    table.sort(form)
    local hdr = request.headers['X-Test']
    return table.concat({
        'method=' .. request.method, 'x-test=' .. (hdr and hdr[1] or ''), 'form=' .. table.concat(form, '&'),
        'len=' .. #request.body,
    }, ';')
end

-- Sends the request body back untouched.
PCSX.WebServer.Handlers['httpreq-echo'] = function(request) return request.body end

PCSX.WebServer.Handlers['httpreq-teapot'] = function(request)
    local body = 'short\0and stout'
    return 'HTTP/1.1 418 I\'m a teapot\r\nContent-Length: ' .. #body .. '\r\n\r\n' .. body
end

local function fetch(opts)
    local co = coroutine.running()
    local done, status, body, err = false
    Support.File.httpRequest(opts, function(s, b, e)
        done, status, body, err = true, s, b, e
        coroutine.resume(co)
    end)
    if not done then coroutine.yield() end
    return status, body, err
end

TestHttpRequest = {}

function TestHttpRequest:test_get()
    local status, body, err = fetch({ url = base .. 'httpreq-info', headers = { ['X-Test'] = 'hello' } })
    eq(status, 200)
    eq(err, nil)
    eq(body, 'method=GET;x-test=hello;form=;len=0')
end

function TestHttpRequest:test_postForm()
    -- The server exposes an x-www-form-urlencoded body as the raw request body, so this checks the binding carried
    -- the POST method, a custom header, and the full form-encoded payload through unchanged.
    local status, body = fetch({
        method = 'POST',
        url = base .. 'httpreq-info',
        headers = { ['Content-Type'] = 'application/x-www-form-urlencoded', ['X-Test'] = 'form' },
        body = 'a=1&b=two%20words',
    })
    eq(status, 200)
    eq(body, 'method=POST;x-test=form;form=;len=17')
end

function TestHttpRequest:test_putMethod()
    local status, body = fetch({ method = 'PUT', url = base .. 'httpreq-info', body = 'x' })
    eq(status, 200)
    eq(body:match('^method=(%u+);'), 'PUT')
end

function TestHttpRequest:test_binaryBodyRoundTrip()
    local bytes = {}
    for i = 0, 255 do table.insert(bytes, string.char(i)) end
    local payload = table.concat(bytes) .. 'a\0b\0\0' .. table.concat(bytes):reverse()
    local status, body = fetch({
        method = 'POST',
        url = base .. 'httpreq-echo',
        headers = { ['Content-Type'] = 'application/octet-stream' },
        body = payload,
    })
    eq(status, 200)
    eq(#body, #payload)
    eq(body == payload, true)
end

function TestHttpRequest:test_nonOkStatusAndBinaryResponse()
    local status, body, err = fetch({ url = base .. 'httpreq-teapot' })
    eq(status, 418)
    eq(body, 'short\0and stout')
    eq(err, nil)
end

function TestHttpRequest:test_notFound()
    local status, body, err = fetch({ url = base .. 'httpreq-nothing-here' })
    eq(status, 404)
    eq(err, nil)
end

function TestHttpRequest:test_connectionRefused()
    local status, body, err = fetch({ url = 'http://127.0.0.1:1/', timeout = 5 })
    eq(status, 0)
    eq(body, '')
    eq(type(err), 'string')
    lu.assertStrContains(err, 'connect')
    passes = passes + 1
end

function TestHttpRequest:test_badArguments()
    lu.assertErrorMsgContains('options table', Support.File.httpRequest, nil, function() end)
    lu.assertErrorMsgContains('url', Support.File.httpRequest, {}, function() end)
    lu.assertErrorMsgContains('callback', Support.File.httpRequest, { url = 'http://x/' })
    local function nop() end
    lu.assertErrorMsgContains('NUL', Support.File.httpRequest, { url = 'http://x/', method = 'POST\0X' }, nop)
    lu.assertErrorMsgContains('NUL', Support.File.httpRequest, { url = 'http://x/\0y' }, nop)
    lu.assertErrorMsgContains('NUL', Support.File.httpRequest, { url = 'http://x/', headers = { A = 'b\0c' } }, nop)
    lu.assertErrorMsgContains('CR or LF', Support.File.httpRequest,
                              { url = 'http://x/', headers = { A = 'b\r\nX-Evil: 1' } }, nop)
    passes = passes + 7
end

function TestHttpRequest:test_throwingCallbackDoesNotStopOthers()
    local co = coroutine.running()
    local second = false
    Support.File.httpRequest({ url = base .. 'httpreq-info' }, function() error('expected test error') end)
    Support.File.httpRequest({ url = base .. 'httpreq-info' }, function(s)
        second = s == 200
        coroutine.resume(co)
    end)
    if not second then coroutine.yield() end
    eq(second, true)
end

function TestHttpRequest:test_badMethodDoesNotLeak()
    -- Each rejected call used to leave an ffi callback allocated, which runs out after a few hundred.
    for i = 1, 300 do
        lu.assertErrorMsgContains('method', Support.File.httpRequest, { method = {}, url = 'http://x/' }, function() end)
    end
    passes = passes + 300
    local status = fetch({ url = base .. 'httpreq-info' })
    eq(status, 200)
end

-- A server that accepts the connection and never answers. Left pending on purpose with no timeout: the run only
-- finishes if quitting cancels the transfer.
function TestHttpRequest:test_zzNeverAnswersIsCancelledAtExit()
    if ffi.os ~= 'Linux' then return end
    ffi.cdef [[
        typedef struct { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; } httpreq_sockaddr_in;
        int socket(int, int, int);
        int bind(int, const void*, uint32_t);
        int listen(int, int);
        int getsockname(int, void*, uint32_t*);
        uint16_t ntohs(uint16_t);
    ]]
    local fd = ffi.C.socket(2, 1, 0)
    lu.assertTrue(fd >= 0)
    local addr = ffi.new('httpreq_sockaddr_in', { 2, 0, 0x0100007f }) -- 127.0.0.1, any free port
    lu.assertEquals(ffi.C.bind(fd, addr, ffi.sizeof(addr)), 0)
    lu.assertEquals(ffi.C.listen(fd, 8), 0)
    local len = ffi.new('uint32_t[1]', ffi.sizeof(addr))
    lu.assertEquals(ffi.C.getsockname(fd, addr, len), 0)
    NeverAnswersFd = fd
    Support.File.httpRequest({ url = string.format('http://127.0.0.1:%d/', ffi.C.ntohs(addr.port)) }, function() end)
    passes = passes + 3
end

function TestHttpRequest:test_zzReport() print('HTTP-REQUEST PASS ' .. passes) end
