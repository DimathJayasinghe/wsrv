# SPDX-License-Identifier: Apache-2.0
# Sans-I/O (ADR-0002): strict HTTP/1.1 handshake parsing and serialisation; base only.
wsrv_add_module(NAME http SOURCES token.cpp request.cpp request_parser.cpp bearer.cpp publish_request.cpp response.cpp host.cpp proxy_header.cpp forwarded.cpp DEPS wsrv::base)
