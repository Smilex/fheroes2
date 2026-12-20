/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2026                                                    *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             *
 ***************************************************************************/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Network
{
    enum class PortMappingMethod : uint8_t
    {
        None,
        UPnP,
        NATPMP
    };

    struct PortMappingResult
    {
        bool mapped{ false };
        PortMappingMethod method{ PortMappingMethod::None };
        uint16_t internalPort{ 0 };
        uint16_t externalPort{ 0 };
        std::string externalAddress;
        std::string gateway;
        std::string error;
    };

    struct PortMappingOptions
    {
        // Optional overrides used for diagnostics and protocol tests. When
        // empty, the mapper discovers devices automatically.
        std::string upnpDescriptionUrl;
        std::string natPmpGateway;
        uint16_t natPmpPort{ 5351 };
    };

    // Maps a UDP port on the local router using UPnP IGD or NAT-PMP.
    // The mapper owns the resulting router mapping and removes it on unmap()
    // or destruction.
    class PortMapper final
    {
    public:
        PortMapper() = default;
        ~PortMapper();

        PortMapper( const PortMapper & ) = delete;
        PortMapper & operator=( const PortMapper & ) = delete;

        bool mapUdpPort( uint16_t internalPort, const PortMappingOptions & options = {} );
        void unmap();

        const PortMappingResult & result() const
        {
            return _result;
        }

    private:
        PortMappingResult _result;
        std::string _upnpControlUrl;
        std::string _upnpServiceType;
        std::string _natPmpGateway;
        uint16_t _natPmpPort{ 0 };
        uint16_t _natPmpExternalPort{ 0 };
        bool _upnpMapped{ false };
        bool _natPmpMapped{ false };
    };

    namespace PortMapping
    {
        // Low-level protocol helpers shared with the headless protocol tests.
        bool parseUpnpIgdDescription( const std::string & xml, const std::string & locationUrl, std::string & controlUrl, std::string & serviceType );
        std::string resolveUpnpUrl( const std::string & locationUrl, const std::string & relativeUrl );

        std::vector<uint8_t> buildNatPmpExternalAddressRequest();
        std::vector<uint8_t> buildNatPmpPortMapRequest( bool udp, uint16_t internalPort, uint16_t suggestedExternalPort, uint32_t lifetimeSeconds );
        std::vector<uint8_t> buildNatPmpDeleteRequest( bool udp, uint16_t internalPort );

        bool parseNatPmpExternalAddressResponse( const std::vector<uint8_t> & response, std::string & address );
        struct NatPmpMapResponse
        {
            uint16_t resultCode{ 0 };
            uint16_t internalPort{ 0 };
            uint16_t externalPort{ 0 };
            uint32_t lifetimeSeconds{ 0 };
        };
        bool parseNatPmpPortMapResponse( const std::vector<uint8_t> & response, NatPmpMapResponse & result );
    }
}
