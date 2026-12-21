FROM alpine:3.21 AS builder
RUN apk add --no-cache g++
WORKDIR /app
COPY crash_relay.cpp ./
RUN g++ -std=c++20 -O2 -static -s crash_relay.cpp -o /crash_relay

FROM scratch
COPY --from=builder /crash_relay /crash_relay
EXPOSE 47820/udp
ENTRYPOINT ["/crash_relay"]
