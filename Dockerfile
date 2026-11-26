FROM gcc:13
WORKDIR /app
COPY server.c .
RUN gcc -O2 -Wall -Wextra -o cabshare server.c
CMD ["./cabshare"]
