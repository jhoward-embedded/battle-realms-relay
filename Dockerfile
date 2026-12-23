FROM gcc:13 AS build
WORKDIR /src
COPY engine/relay.cpp engine/relay.hpp engine/websocket.hpp ./engine/
COPY tools/relay_server.cpp ./tools/
RUN g++ -O2 -std=c++20 -pthread -Iengine tools/relay_server.cpp engine/relay.cpp -o relay_server

FROM gcc:13
COPY --from=build /src/relay_server /usr/local/bin/relay_server
ENV PORT=8080
EXPOSE 8080
CMD ["relay_server"]
