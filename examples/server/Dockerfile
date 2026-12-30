FROM mcr.microsoft.com/dotnet/aspnet:11.0@sha256:7307feb1b08419ff3d001b9f0280fbc090f5ec31f8de3caddac5b460e9e284a9 AS base
WORKDIR /app
EXPOSE 8080

FROM mcr.microsoft.com/dotnet/sdk:11.0@sha256:d50f6bd1a60bcc7a16eb0ea542e5663a7ddba5308a35f106c53e5c4465873831 AS build
WORKDIR /src
COPY ["examples/server/server.csproj", "examples/server/"]
COPY ["abstractions/src/Nefarius.Vicius.Abstractions.csproj", "abstractions/src/"]
COPY ["abstractions/Directory.Build.props", "abstractions/"]
COPY ["abstractions/Directory.Build.targets", "abstractions/"]
RUN dotnet restore "examples/server/server.csproj"
COPY examples/server/ examples/server/
COPY abstractions/src/ abstractions/src/
COPY abstractions/README.md abstractions/README.md
COPY assets/NSS-128x128.png assets/NSS-128x128.png
WORKDIR "/src/examples/server"
RUN dotnet build "server.csproj" -c Release

FROM build AS publish
RUN dotnet publish "server.csproj" -c Release -o /app/publish /p:UseAppHost=false --no-build

FROM base AS final
WORKDIR /app
COPY --from=publish /app/publish .
RUN mkdir -p /app/logs/archived && chown -R "$APP_UID" /app/logs
USER $APP_UID
ENTRYPOINT ["dotnet", "server.dll"]
