/*
 * Ryan Hoo
 * u1511875
 *
 * friendlist.c - A concurrent web-based friend-graph manager.
 *
 * Based on:
 *  tiny.c - A simple, iterative HTTP/1.0 Web server that uses the 
 *      GET method to serve static and dynamic content.
 *   Tiny Web server
 *   Dave O'Hallaron
 *   Carnegie Mellon University
 */
#include "csapp.h"
#include "dictionary.h"
#include "more_string.h"

static void *handle_client(void *vargp);
static void doit(int fd);
static dictionary_t *read_requesthdrs(rio_t *rp);
static int read_postquery(rio_t *rp, dictionary_t *headers, dictionary_t *d);
static void clienterror(int fd, const char *cause, const char *errnum, 
                        const char *shortmsg, const char *longmsg);
static void serve_request(int fd, const char *uri, dictionary_t *query);
static void serve_friends(int fd, dictionary_t *query);
static void serve_befriend(int fd, dictionary_t *query);
static void serve_unfriend(int fd, dictionary_t *query);
static void serve_introduce(int fd, dictionary_t *query);

static char *read_response_body(rio_t *rp, dictionary_t *headers);
static int fetch_remote_friends(char *host, char *port, const char *friend_name,
                                char ***friends_out);

static void free_friend_set(void *set);
static dictionary_t *get_or_create_friends(const char *user);
static void add_friend_pair(const char *user1, const char *user2);
static void remove_friend_pair(const char *user1, const char *user2);
static char *format_friends(const char *user);
static void free_string_array(char **strs);
static int uri_path_is(const char *uri, const char *path);
static int parse_content_length(dictionary_t *headers, long *len_out);
static void send_text_response(int fd, const char *body);

/* Maps each user name to a dictionary representing its set of friends. */
static dictionary_t *friends_table;
static pthread_mutex_t friends_lock = PTHREAD_MUTEX_INITIALIZER;

int main(int argc, char **argv) {
  int listenfd, connfd;
  socklen_t clientlen;
  struct sockaddr_storage clientaddr;
  pthread_t tid;

  /* Check command line args */
  if (argc != 2) {
    fprintf(stderr, "usage: %s <port>\n", argv[0]);
    exit(1);
  }

  friends_table = make_dictionary(COMPARE_CASE_SENS, free_friend_set);

  listenfd = Open_listenfd(argv[1]);

  /* Don't kill the server if there's an error, because
     we want to survive errors due to a client. But we
     do want to report errors. */
  exit_on_error(0);

  /* Also, don't stop on broken connections: */
  Signal(SIGPIPE, SIG_IGN);

  while (1) {
    clientlen = sizeof(clientaddr);
    connfd = Accept(listenfd, (SA *)&clientaddr, &clientlen);
    if (connfd >= 0) {
      int *connfdp = malloc(sizeof(int));
      if (!connfdp) {
        Close(connfd);
        continue;
      }
      *connfdp = connfd;
      int rc = pthread_create(&tid, NULL, handle_client, connfdp);
      if (rc != 0) {
        posix_error(rc, "Pthread_create error");
        free(connfdp);
        Close(connfd);
      }
    }
  }
}

/*
 * handle_client - serve a single client connection in a detached thread
 */
static void *handle_client(void *vargp) {
  int connfd = *((int *)vargp);

  free(vargp);
  Pthread_detach(Pthread_self());
  doit(connfd);
  Close(connfd);
  return NULL;
}

/*
 * doit - handle one HTTP request/response transaction
 */
void doit(int fd) {
  char buf[MAXLINE], *method, *uri, *version;
  rio_t rio;
  dictionary_t *headers, *query;

  /* Read request line and headers */
  Rio_readinitb(&rio, fd);
  if (Rio_readlineb(&rio, buf, MAXLINE) <= 0)
    return;
  
  if (!parse_request_line(buf, &method, &uri, &version)) {
    /* parse_request_line sets outputs to static "?" on failure, so do not free */
    clienterror(fd, method, "400", "Bad Request",
                "Friendlist did not recognize the request");
    return;
  }

  if (strcasecmp(version, "HTTP/1.0")
      && strcasecmp(version, "HTTP/1.1")) {
    clienterror(fd, version, "501", "Not Implemented",
                "Friendlist does not implement that version");
  } else if (strcasecmp(method, "GET")
             && strcasecmp(method, "POST")) {
    clienterror(fd, method, "501", "Not Implemented",
                "Friendlist does not implement that method");
  } else {
    headers = read_requesthdrs(&rio);
    if (headers) {
      /* Parse all query arguments into a dictionary */
      query = make_dictionary(COMPARE_CASE_SENS, free);
      parse_uriquery(uri, query);
      if (!strcasecmp(method, "POST") && !read_postquery(&rio, headers, query)) {
        clienterror(fd, method, "400", "Bad Request",
                    "Friendlist could not read POST data");
      } else {
        serve_request(fd, uri, query);
      }

      /* Clean up */
      free_dictionary(query);
      free_dictionary(headers);
    }
  }

  /* Clean up status line */
  free(method);
  free(uri);
  free(version);
}

/*
 * read_requesthdrs - read HTTP request headers
 */
dictionary_t *read_requesthdrs(rio_t *rp) {
  char buf[MAXLINE];
  dictionary_t *d = make_dictionary(COMPARE_CASE_INSENS, free);

  while (Rio_readlineb(rp, buf, MAXLINE) > 0) {
    if (!strcmp(buf, "\r\n") || !strcmp(buf, "\n"))
      return d;
    parse_header_line(buf, d);
  }

  free_dictionary(d);
  return NULL;
}

/*
 * read_postquery - read and parse URL-encoded POST body into dest
 */
int read_postquery(rio_t *rp, dictionary_t *headers, dictionary_t *dest) {
  char *type, *buffer;
  long len;
  ssize_t n;
  
  if (!parse_content_length(headers, &len))
    return 0;
  if (len <= 0)
    return 1;

  buffer = malloc((size_t)len + 1);
  if (!buffer)
    return 0;

  n = Rio_readnb(rp, buffer, (size_t)len);
  if (n != (ssize_t)len) {
    free(buffer);
    return 0;
  }
  buffer[len] = 0;

  type = dictionary_get(headers, "Content-Type");
  if (type && (!strcasecmp(type, "application/x-www-form-urlencoded")
               || !strncasecmp(type, "application/x-www-form-urlencoded;", 34))) {
    parse_query(buffer, dest);
  }

  free(buffer);
  return 1;
}

static char *ok_header(size_t len, const char *content_type) {
  char *len_str, *header;
  
  header = append_strings("HTTP/1.0 200 OK\r\n",
                          "Server: Friendlist Web Server\r\n",
                          "Connection: close\r\n",
                          "Content-length: ", len_str = to_string(len), "\r\n",
                          "Content-type: ", content_type, "\r\n\r\n",
                          NULL);
  free(len_str);

  return header;
}

static void send_text_response(int fd, const char *body) {
  size_t len = strlen(body);
  char *header = ok_header(len, "text/plain; charset=utf-8");

  Rio_writen(fd, header, strlen(header));
  free(header);
  if (len > 0)
    Rio_writen(fd, (void *)body, len);
}

static void free_friend_set(void *set) {
  free_dictionary((dictionary_t *)set);
}

static dictionary_t *get_or_create_friends(const char *user) {
  dictionary_t *set = dictionary_get(friends_table, user);
  if (!set) {
    set = make_dictionary(COMPARE_CASE_SENS, NULL);
    dictionary_set(friends_table, user, set);
  }
  return set;
}

static void add_friend_pair(const char *user1, const char *user2) {
  dictionary_t *set1, *set2;

  if (!strcmp(user1, user2))
    return;

  set1 = get_or_create_friends(user1);
  set2 = get_or_create_friends(user2);
  dictionary_set(set1, user2, NULL);
  dictionary_set(set2, user1, NULL);
}

static void remove_friend_pair(const char *user1, const char *user2) {
  dictionary_t *set1, *set2;

  if (!strcmp(user1, user2))
    return;

  set1 = dictionary_get(friends_table, user1);
  set2 = dictionary_get(friends_table, user2);

  if (set1) {
    dictionary_remove(set1, user2);
    if (dictionary_count(set1) == 0)
      dictionary_remove(friends_table, user1);
  }
  if (set2) {
    dictionary_remove(set2, user1);
    if (dictionary_count(set2) == 0)
      dictionary_remove(friends_table, user2);
  }
}

static char *format_friends(const char *user) {
  dictionary_t *set = dictionary_get(friends_table, user);
  const char **keys;
  char *body;

  if (!set)
    return strdup("");

  keys = dictionary_keys(set);
  body = join_strings(keys, '\n');
  free(keys);
  return body;
}

static void free_string_array(char **strs) {
  int i;

  if (!strs)
    return;
  for (i = 0; strs[i] != NULL; i++)
    free(strs[i]);
  free(strs);
}

static int uri_path_is(const char *uri, const char *path) {
  size_t len = strlen(path);
  return !strncmp(uri, path, len)
         && (uri[len] == '\0' || uri[len] == '?' || uri[len] == '#');
}

/*
 * parse_content_length - sets *len_out to -1 if absent, or parsed non-negative
 * length; returns 0 if the Content-Length header is malformed
 */
static int parse_content_length(dictionary_t *headers, long *len_out) {
  char *len_str = dictionary_get(headers, "Content-Length");
  char *endptr;
  long len;

  if (!len_str) {
    *len_out = -1;
    return 1;
  }
  len = strtol(len_str, &endptr, 10);
  if (len_str[0] == '\0' || *endptr != '\0' || len < 0)
    return 0;

  *len_out = len;
  return 1;
}

/*
 * serve_friends - respond with newline-separated friends of user
 */
static void serve_friends(int fd, dictionary_t *query) {
  char *user = dictionary_get(query, "user");
  char *body;

  if (!user) {
    clienterror(fd, "user", "400", "Bad Request",
                "Missing required parameter");
    return;
  }

  pthread_mutex_lock(&friends_lock);
  body = format_friends(user);
  pthread_mutex_unlock(&friends_lock);

  send_text_response(fd, body);
  free(body);
}

/*
 * serve_befriend - symmetrically add each listed friend for user
 */
static void serve_befriend(int fd, dictionary_t *query) {
  char *user = dictionary_get(query, "user");
  char *friends_arg = dictionary_get(query, "friends");
  char **friends;
  char *body;
  int i;

  if (!user || !friends_arg) {
    clienterror(fd, "befriend", "400", "Bad Request",
                "Missing required parameter");
    return;
  }

  friends = split_string(friends_arg, '\n');

  pthread_mutex_lock(&friends_lock);
  for (i = 0; friends[i] != NULL; i++)
    add_friend_pair(user, friends[i]);
  body = format_friends(user);
  pthread_mutex_unlock(&friends_lock);

  free_string_array(friends);
  send_text_response(fd, body);
  free(body);
}

/*
 * serve_unfriend - symmetrically remove each listed friend from user
 */
static void serve_unfriend(int fd, dictionary_t *query) {
  char *user = dictionary_get(query, "user");
  char *friends_arg = dictionary_get(query, "friends");
  char **friends;
  char *body;
  int i;

  if (!user || !friends_arg) {
    clienterror(fd, "unfriend", "400", "Bad Request",
                "Missing required parameter");
    return;
  }

  friends = split_string(friends_arg, '\n');

  pthread_mutex_lock(&friends_lock);
  for (i = 0; friends[i] != NULL; i++)
    remove_friend_pair(user, friends[i]);
  body = format_friends(user);
  pthread_mutex_unlock(&friends_lock);

  free_string_array(friends);
  send_text_response(fd, body);
  free(body);
}

/*
 * read_response_body - read HTTP response body using Content-Length or until EOF
 */
static char *read_response_body(rio_t *rp, dictionary_t *headers) {
  long len;
  char *body;

  if (!parse_content_length(headers, &len))
    return NULL;

  if (len >= 0) {
    body = malloc((size_t)len + 1);
    if (!body)
      return NULL;

    if (len > 0 && rio_readnb(rp, body, (size_t)len) != (ssize_t)len) {
      free(body);
      return NULL;
    }
    body[len] = '\0';
    return body;
  } else {
    size_t cap = MAXBUF;
    size_t total = 0;
    ssize_t n;

    body = malloc(cap);
    if (!body)
      return NULL;

    while ((n = rio_readnb(rp, body + total, cap - total - 1)) > 0) {
      total += (size_t)n;
      if (cap - total - 1 == 0) {
        size_t new_cap = cap * 2;
        char *new_body = realloc(body, new_cap);
        if (!new_body) {
          free(body);
          return NULL;
        }
        body = new_body;
        cap = new_cap;
      }
    }

    if (n < 0) {
      free(body);
      return NULL;
    }
    body[total] = '\0';
    return body;
  }
}

/*
 * fetch_remote_friends - query host:port for friend_name's friends list
 */
static int fetch_remote_friends(char *host, char *port, const char *friend_name,
                                char ***friends_out) {
  int clientfd;
  char *encoded_friend, *req, *body;
  char buf[MAXLINE], *version, *status, *desc;
  dictionary_t *resp_headers;
  rio_t rio;
  int ok;

  encoded_friend = query_encode(friend_name);
  req = append_strings("GET /friends?user=", encoded_friend, " HTTP/1.0\r\n",
                       "Host: ", host, ":", port, "\r\n",
                       "Connection: close\r\n\r\n",
                       NULL);
  free(encoded_friend);

  clientfd = open_clientfd(host, port);
  if (clientfd < 0) {
    free(req);
    return 0;
  }

  if (rio_writen(clientfd, req, strlen(req)) < 0) {
    free(req);
    Close(clientfd);
    return 0;
  }
  free(req);

  Rio_readinitb(&rio, clientfd);
  if (rio_readlineb(&rio, buf, MAXLINE) <= 0) {
    Close(clientfd);
    return 0;
  }

  if (!parse_status_line(buf, &version, &status, &desc)) {
    Close(clientfd);
    return 0;
  }
  ok = !strcmp(status, "200");
  free(version);
  free(status);
  free(desc);
  if (!ok) {
    Close(clientfd);
    return 0;
  }

  resp_headers = read_requesthdrs(&rio);
  if (!resp_headers) {
    Close(clientfd);
    return 0;
  }

  body = read_response_body(&rio, resp_headers);
  free_dictionary(resp_headers);
  Close(clientfd);

  if (!body)
    return 0;

  *friends_out = split_string(body, '\n');
  free(body);
  return 1;
}

/*
 * serve_introduce - import friend and friend's friends from host:port for user
 */
static void serve_introduce(int fd, dictionary_t *query) {
  char *user = dictionary_get(query, "user");
  char *friend_name = dictionary_get(query, "friend");
  char *host = dictionary_get(query, "host");
  char *port = dictionary_get(query, "port");
  char **remote_friends;
  char *body;
  int i;

  if (!user || !friend_name || !host || !port) {
    clienterror(fd, "introduce", "400", "Bad Request",
                "Missing required parameter");
    return;
  }

  if (!fetch_remote_friends(host, port, friend_name, &remote_friends)) {
    clienterror(fd, host, "502", "Bad Gateway",
                "Friendlist could not contact remote server");
    return;
  }

  /* Update the friend table only after network I/O finishes to avoid deadlocks. */
  pthread_mutex_lock(&friends_lock);
  add_friend_pair(user, friend_name);
  for (i = 0; remote_friends[i] != NULL; i++)
    add_friend_pair(user, remote_friends[i]);
  body = format_friends(user);
  pthread_mutex_unlock(&friends_lock);

  free_string_array(remote_friends);
  send_text_response(fd, body);
  free(body);
}

/*
 * serve_request - dispatch query to the requested endpoint
 */
static void serve_request(int fd, const char *uri, dictionary_t *query) {
  if (uri_path_is(uri, "/friends")) {
    serve_friends(fd, query);
  } else if (uri_path_is(uri, "/befriend")) {
    serve_befriend(fd, query);
  } else if (uri_path_is(uri, "/unfriend")) {
    serve_unfriend(fd, query);
  } else if (uri_path_is(uri, "/introduce")) {
    serve_introduce(fd, query);
  } else {
    clienterror(fd, uri, "404", "Not Found",
                "Friendlist did not recognize the endpoint");
  }
}

/*
 * clienterror - returns an error message to the client
 */
void clienterror(int fd, const char *cause, const char *errnum, 
                 const char *shortmsg, const char *longmsg) {
  size_t len;
  char *header, *body, *len_str;

  body = append_strings("<html><title>Friendlist Error</title>",
                        "<body bgcolor=""ffffff"">\r\n",
                        errnum, " ", shortmsg,
                        "<p>", longmsg, ": ", cause,
                        "<hr><em>Friendlist Server</em>\r\n",
                        NULL);
  len = strlen(body);

  /* Print the HTTP response */
  header = append_strings("HTTP/1.0 ", errnum, " ", shortmsg, "\r\n",
                          "Content-type: text/html; charset=utf-8\r\n",
                          "Content-length: ", len_str = to_string(len), "\r\n\r\n",
                          NULL);
  free(len_str);
  
  Rio_writen(fd, header, strlen(header));
  Rio_writen(fd, body, len);

  free(header);
  free(body);
}
