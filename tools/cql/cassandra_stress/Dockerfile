FROM eclipse-temurin:11-jre

# @note archive.apache.org keeps every release; downloads.apache.org drops all but the latest
RUN curl -fsSL https://archive.apache.org/dist/cassandra/5.0.8/apache-cassandra-5.0.8-bin.tar.gz | tar -xz
ENV PATH="/apache-cassandra-5.0.8/tools/bin:${PATH}"
