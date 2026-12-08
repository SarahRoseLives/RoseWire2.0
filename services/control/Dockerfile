FROM golang:1.26-alpine AS build
WORKDIR /src
COPY go.mod go.sum ./
RUN go mod download
COPY . .
RUN CGO_ENABLED=0 go build -trimpath -o /out/rosewire-control ./cmd/rosewire-control \
 && CGO_ENABLED=0 go build -trimpath -o /out/rosewire-admin ./cmd/rosewire-admin

FROM alpine:3.22
RUN addgroup -S rosewire && adduser -S -G rosewire rosewire \
 && apk add --no-cache ca-certificates
COPY --from=build /out/rosewire-control /usr/local/bin/rosewire-control
COPY --from=build /out/rosewire-admin /usr/local/bin/rosewire-admin
RUN mkdir -p /data && chown rosewire:rosewire /data
USER rosewire
ENV SIGNING_KEY_FILE=/data/account_signing.key
EXPOSE 8080 8081
ENTRYPOINT ["/usr/local/bin/rosewire-control"]
