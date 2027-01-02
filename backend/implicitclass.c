//
// implicitclass backend for implementing an implicit-class-like behavior
// of redundant print servers managed by cups-browsed.
//
// Copyright 2015-2022 by OpenPrinting
// Copyright 2015-2022 by Till Kamppeter
// Copyright 2018-2019 by Deepak Patankar
//
// This is based on dnssd.c of CUPS
// dnssd.c copyright notice is follows:
//
// Copyright 2008-2015 by Apple Inc.
//
// Licensed under Apache License v2.0.  See the file "LICENSE" for more
// information.
//

//
// Include necessary headers.
//

#include <config.h>
#include <cups/cups.h>
#include <cups/array.h>
#include <cups/backend.h>
#include <ctype.h>
#include <stdio.h>
#include <fcntl.h>
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <ppd/ppd-filter.h>
#include <cupsfilters/ipp.h>


//
// Local globals...
//

// IPP Attribute which cups-browsed uses to tell us the destination queue for
// the current job
#define CUPS_BROWSED_DEST_PRINTER "cups-browsed-dest-printer"

static int		job_canceled = 0; // Set to 1 on SIGTERM


//
// Local functions...
//

static int		filter_with_ppd(int inputfd, int outputfd,
					int inputseekable,
					cf_filter_data_t *data,
					void *parameters);
static void		sigterm_handler(int sig);
#ifdef HAVE_CFFILTERRUNASUSER
static int		backend_runs_as_root(const char *backend);
static int		get_cups_user(uid_t *user, gid_t *group);
#endif // HAVE_CFFILTERRUNASUSER


//
// 'main()' - Browse for printers.
//

int					// O - Exit status
main(int  argc,				// I - Number of command-line args
     char *argv[])			// I - Command-line arguments
{
  const char	*device_uri;            // URI with which we were called
  char scheme[64], username[32], queue_name[1024], resource[32],
       printer_uri[1024], document_format[256], resolution[16];
  int port, status;
  const char *ptr1 = NULL;
  const char *input_format, *submitted_format;
  char *ptr2, *ptr3, *ptr4;
  const char *job_id;
  int i;
  char dest_host[1024];	// Destination host
  ipp_t *request, *response;
  ipp_attribute_t *attr;
  char uri[HTTP_MAX_URI];
  static const char *pattrs[] =
                {
                  "printer-defaults"
                };
#if defined(HAVE_SIGACTION) && !defined(HAVE_SIGSET)
  struct sigaction action;		// Actions for POSIX signals
#endif // HAVE_SIGACTION && !HAVE_SIGSET

  //
  // Don't buffer stderr, and catch SIGTERM...
  //

  setbuf(stderr, NULL);

#ifdef HAVE_SIGSET // Use System V signals over POSIX to avoid bugs
  sigset(SIGTERM, sigterm_handler);
#elif defined(HAVE_SIGACTION)
  memset(&action, 0, sizeof(action));

  sigemptyset(&action.sa_mask);
  action.sa_handler = sigterm_handler;
  sigaction(SIGTERM, &action, NULL);
#else
  signal(SIGTERM, sigterm_handler);
#endif // HAVE_SIGSET

  //
  // Check command-line...
  //

  if (argc >= 6)
  {
    if ((device_uri = getenv("DEVICE_URI")) == NULL)
    {
      if (!argv || !argv[0] || !strchr(argv[0], ':'))
	return (-1);

      device_uri = argv[0];
    }
    status = httpSeparateURI(HTTP_URI_CODING_ALL, device_uri,
			     scheme, sizeof(scheme),
			     username, sizeof(username),
			     queue_name, sizeof(queue_name),
			     &port,
			     resource, sizeof(resource));
    if (status != HTTP_URI_STATUS_OK &&
	status != HTTP_URI_STATUS_UNKNOWN_SCHEME)
    {
      fprintf(stderr, "ERROR: Incorrect device URI syntax: %s\n",
	      device_uri);
      return (CUPS_BACKEND_STOP);
    }
    httpAssembleURIf(HTTP_URI_CODING_ALL, uri, sizeof(uri), "ipp", NULL,
		     "localhost", ippPort(), "/printers/%s", queue_name);
    job_id = argv[1];
    for (i = 0; i < 120 && !job_canceled; i++)
    {
      // Wait up to 60 sec for cups-browsed to supply the destination host
      // Try reading the option in which cups-browsed has deposited the
      // destination host
      request = ippNewRequest(IPP_OP_GET_PRINTER_ATTRIBUTES);
      ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI, "printer-uri", NULL,
		   uri);
      ippAddStrings(request, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
		    "requested-attributes",
		    sizeof(pattrs) / sizeof(pattrs[0]),
		    NULL, pattrs);
      ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_NAME,
		   "requesting-user-name",
		   NULL, cupsUser());
      if ((response = cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/")) ==
	  NULL)
	goto failed;
      for (attr = ippFirstAttribute(response); attr != NULL;
	   attr = ippNextAttribute(response))
      {
	while (attr != NULL && ippGetGroupTag(attr) != IPP_TAG_PRINTER)
	  attr = ippNextAttribute(response);
	if (attr == NULL)
	  break;
	ptr1 = NULL;
	while (attr != NULL && ippGetGroupTag(attr) ==
	       IPP_TAG_PRINTER)
	{
	  if (!strcmp(ippGetName(attr),
		      CUPS_BROWSED_DEST_PRINTER "-default"))
	    ptr1 = ippGetString(attr, 0, NULL);
	  if (ptr1 != NULL)
	    break;
	  attr = ippNextAttribute(response);
	}
	if (ptr1 != NULL)
	  break;
      }
      fprintf(stderr, "DEBUG: Read " CUPS_BROWSED_DEST_PRINTER " option: %s\n",
	      (ptr1 ? ptr1 : "Option not found"));
      if (ptr1 == NULL)
	goto failed;
      // Destination host is between double quotes, as double quotes are
      // illegal in host names one easily recognizes whether the option is
      // complete and avoids accepting a partially written host name
      if (*ptr1 != '"')
	goto failed;
      ptr1 ++;
      // Check whether option was set for this job, if not, keep waiting
      if (strncmp(ptr1, job_id, strlen(job_id)) != 0)
	goto failed;
      ptr1 += strlen(job_id);
      if (*ptr1 != ' ')
	goto failed;
      ptr1 ++;
      // Read destination host name (or message) and check whether it is
      // complete (second double quote)
      if ((ptr2 = strchr(ptr1, '"')) != NULL)
      {
	*ptr2 = '\0';
	break;
      }
    failed:
      // Pause half a second before next attempt
      usleep(500000);
    }

    // Job got canceled while we were waiting for cups-browsed
    if (job_canceled)
      return (CUPS_BACKEND_OK);

    if (i >= 120)
    {
      // Timeout, no useful data from cups-browsed received
      fprintf(stderr, "ERROR: No destination host name supplied by cups-browsed for printer \"%s\", is cups-browsed running?\n",
	      queue_name);
      return (CUPS_BACKEND_STOP);
    }
    strncpy(dest_host, ptr1, sizeof(dest_host) - 1);
    if (!strcmp(dest_host, "NO_DEST_FOUND"))
    {
      // All remote queues are either disabled or not accepting jobs, let
      // CUPS retry after the usual interval
      fprintf(stderr,
	      "ERROR: No suitable destination host found by cups-browsed, retrying later\n");
      sleep(60);
      return (CUPS_BACKEND_RETRY_CURRENT);
    }
    else if (!strcmp(dest_host, "ALL_DESTS_BUSY"))
    {
      // We queue on the client and all remote queues are busy, so we wait
      // 5 sec  and check again then
      fprintf(stderr,
	      "DEBUG: No free destination host found by cups-browsed, retrying in 5 sec.\n");
      sleep(5);
      return (CUPS_BACKEND_RETRY_CURRENT);
    }
    else
    {
      // We have the destination host name now, do the job
      char *title;
      int num_options = 0;
      cups_option_t *options = NULL;
      int fd, nullfd;
      cf_filter_data_t filter_data;
      cf_filter_universal_parameter_t universal_parameters;
      cf_filter_external_t ipp_backend_params;
      cf_filter_filter_in_chain_t pdf_in_chain,
	                          universal_in_chain,
	                          ipp_in_chain;
#ifdef HAVE_CFFILTERRUNASUSER
      cf_filter_run_as_user_t pdf_as_user,
				universal_as_user,
				ipp_as_user;
      uid_t user = 0;
      gid_t group = 0;
#endif // HAVE_CFFILTERRUNASUSER
      cups_array_t *filter_chain;
      int retval;
      cf_filter_function_t first_filter = NULL;
      ppd_file_t *ppd;
      ppd_attr_t *ppd_attr;

      fprintf(stderr,
	      "DEBUG: Received destination host name from cups-browsed: printer-uri %s\n",
	      ptr1);

#ifdef HAVE_CFFILTERRUNASUSER
      // Like cupsd, never run the filters as root
      if (get_cups_user(&user, &group) < 0 && getuid() == 0)
      {
	fprintf(stderr,
		"ERROR: Unable to determine the user to run the filters as.\n");
	return (CUPS_BACKEND_FAILED);
      }
#endif // HAVE_CFFILTERRUNASUSER

      // Parse the command line options and prepare them for the new print
      // job
      cupsSetUser(argv[2]);
      title = argv[3];
      if (title == NULL)
      {
	if (argc == 7)
	{
	  if ((title = strrchr(argv[6], '/')) != NULL)
	    title ++;
	  else
	    title = argv[6];
	}
	else
	  title = "(stdin)";
      }
      num_options = cupsAddOption("copies", argv[4], num_options, &options);
      num_options = cupsParseOptions(argv[5], num_options, &options);
      if (argc == 7)
	fd = open(argv[6], O_RDONLY);
      else
	fd = 0; // stdin

      // Finding the document format in which the pdftoippprinter will
      // convert the pdf file, and the resolution requested for the job
      if ((ptr3 = strchr(ptr1, ' ')) == NULL ||
	  (ptr4 = strchr(ptr3 + 1, ' ')) == NULL)
      {
	fprintf(stderr,
		"ERROR: Incomplete destination from cups-browsed: %s\n", ptr1);
	return (CUPS_BACKEND_STOP);
      }
      *ptr3++ = '\0';
      *ptr4++ = '\0';

      strncpy(printer_uri, ptr1, sizeof(printer_uri) - 1);
      strncpy(document_format, ptr3, sizeof(document_format) - 1);
      strncpy(resolution, ptr4, sizeof(resolution) - 1);

      fprintf(stderr,
	      "DEBUG: Received job for the printer with the destination uri - %s, Final-document format for the printer - %s and requested resolution - %s\n",
	      printer_uri, document_format, resolution);

      // Adjust option list for the cfFilterUniversal() filter function call
      num_options = cupsAddOption("Resolution", resolution,
				  num_options, &options);
      num_options = cupsRemoveOption("cups-browsed-dest-printer",
				     num_options, &options);
      num_options = cupsRemoveOption("cups-browsed",
				     num_options, &options);

      // On the queues of cups-browsed CUPS passes PDF, JPEG, PNG, and TIFF
      // on as they are (see queue_filter_lines() in cups-browsed.c), and
      // pdftopdf or imagetopdf runs here as the first filter (see
      // filter_with_ppd()), where the destination printer is known.
      //
      // PDF which still has to be laid out arrives with the same final
      // type, "application/vnd.cups-pdf", as PDF which a filter of CUPS has
      // laid out already, and the type under which the job was submitted
      // tells them apart. Laid out already is the input when the queue has
      // the PPD of an older cups-browsed, and when the job was submitted as
      // "application/vnd.cups-pdf" or as an image of another type (CUPS has
      // run imagetopdf for those).
      ppd = ppdOpenFile(getenv("PPD"));
      for (ppd_attr = ppdFindAttr(ppd, "cupsFilter2", NULL); ppd_attr;
	   ppd_attr = ppdFindNextAttr(ppd, "cupsFilter2", NULL))
	if (!strncmp(ppd_attr->value, "application/pdf ", 16))
	  break;
      input_format = getenv("FINAL_CONTENT_TYPE");
      submitted_format = getenv("CONTENT_TYPE");
      if (ppd_attr == NULL || input_format == NULL)
	input_format = "application/vnd.cups-pdf";
      else if (!strcasecmp(input_format, "application/vnd.cups-pdf") &&
	       (submitted_format == NULL ||
		(strcasecmp(submitted_format, "application/vnd.cups-pdf") &&
		 (strncasecmp(submitted_format, "image/", 6) ||
		  !strcasecmp(submitted_format, "image/urf") ||
		  !strcasecmp(submitted_format, "image/pwg-raster")))))
	input_format = "application/pdf";
      ppdClose(ppd);
      fprintf(stderr, "DEBUG: Input format of the job: %s\n",
	      input_format);

      if (!strcasecmp(input_format, "application/pdf"))
	first_filter = ppdFilterPDFToPDF;
      else if (!strcasecmp(input_format, "image/jpeg") ||
	       !strcasecmp(input_format, "image/png") ||
	       !strcasecmp(input_format, "image/tiff"))
	first_filter = ppdFilterImageToPDF;

      // Set up filter data record to be used by the filter functions to
      // process the job
      filter_data.printer = printer_uri;
      filter_data.job_id = atoi(argv[1]);
      filter_data.job_user = argv[2];
      filter_data.job_title = title;
      filter_data.copies = atoi(argv[4]);
      filter_data.content_type = "application/vnd.cups-pdf";
      filter_data.final_content_type = document_format;
      filter_data.job_attrs = NULL;        // We use command line options
      filter_data.printer_attrs =
	cfGetPrinterAttributes4(printer_uri, NULL, 0, NULL, 0, 1, 0);
                                           // Poll the printer attributes from
					   // the printer
      filter_data.header = NULL;           // CUPS Raster header (not used here)
      filter_data.num_options = num_options;
      filter_data.options = options;       // Command line options from 5th
					   // arg
      filter_data.extension = NULL;
      filter_data.back_pipe[0] = -1;
      filter_data.back_pipe[1] = -1;
      filter_data.side_pipe[0] = -1;
      filter_data.side_pipe[1] = -1;
      filter_data.logfunc = cfCUPSLogFunc;  // Logging scheme of CUPS
      filter_data.logdata = NULL;
      filter_data.iscanceledfunc = cfCUPSIsCanceledFunc; // Job-is-canceled
							 // function
      filter_data.iscanceleddata = &job_canceled;

      // If the polling of the printer's IPP attributes has failed, it
      // means most probably that it is not a driverless IPP printer
      // (IPP 2.x) but a legacy IPP printer (IPP 1.x) which usually
      // has unsufficient capability info. Therefore we fall back to
      // the PPD file here which contains some info from the printer's
      // DNS-SD record.
      //
      // If we have successfully polled the IPP attributes from the
      // printer, these attributes are the most precise printer
      // capability info and as the queue's PPD is only for the
      // cluster we prefer the IPP attributes.
      if (filter_data.printer_attrs == NULL &&
	  ppdFilterLoadPPDFile(&filter_data, getenv("PPD")) < 0)
      {
	ippDelete(response);
	fprintf(stderr,
		"ERROR: Unable to get sufficient capability info of the destination printer.\n");
	return (CUPS_BACKEND_FAILED);
      }

      cfFilterOpenBackAndSidePipes(&filter_data);

      // Parameters for cfFilterUniversal() call
      universal_parameters.actual_output_type = NULL;
      memset(&(universal_parameters.texttopdf_params), 0,
	     sizeof(cf_filter_texttopdf_parameter_t));

      // Parameters for cfFilterExternalCUPS() call for IPP backend
      ipp_backend_params.filter = "ipp";
      ipp_backend_params.exec_mode = 1;
      ipp_backend_params.num_options = 0;
      ipp_backend_params.options = NULL;
      ipp_backend_params.envp = NULL;
      cfFilterAddEnvVar("DEVICE_URI", printer_uri, &ipp_backend_params.envp);

      // Filter chain entry for pdftopdf or imagetopdf (see
      // filter_with_ppd()), only used for input which CUPS passed on as
      // it is
      pdf_in_chain.function = filter_with_ppd;
      pdf_in_chain.parameters = &first_filter;
      pdf_in_chain.name =
	(first_filter == ppdFilterImageToPDF ? "imagetopdf" : "pdftopdf");

      // Filter chain entry for the ppdFilterUniversal() filter function call
      universal_in_chain.function = ppdFilterUniversal;
      universal_in_chain.parameters = &universal_parameters;
      universal_in_chain.name = "Filters";

      // Filter chain entry for the IPP CUPS backend call
      ipp_in_chain.function = ppdFilterExternalCUPS;
      ipp_in_chain.parameters = &ipp_backend_params;
      ipp_in_chain.name = "Backend";

#ifdef HAVE_CFFILTERRUNASUSER
      // Run the filters and the backend as cupsd would: filters as the
      // CUPS user, the backend as root only if its permissions say so
      pdf_as_user.function = pdf_in_chain.function;
      pdf_as_user.parameters = pdf_in_chain.parameters;
      pdf_as_user.root = 0;
      pdf_as_user.user = user;
      pdf_as_user.group = group;
      pdf_in_chain.function = cfFilterRunAsUser;
      pdf_in_chain.parameters = &pdf_as_user;

      universal_as_user.function = universal_in_chain.function;
      universal_as_user.parameters = universal_in_chain.parameters;
      universal_as_user.root = 0;
      universal_as_user.user = user;
      universal_as_user.group = group;
      universal_in_chain.function = cfFilterRunAsUser;
      universal_in_chain.parameters = &universal_as_user;

      ipp_as_user.function = ipp_in_chain.function;
      ipp_as_user.parameters = ipp_in_chain.parameters;
      ipp_as_user.root = backend_runs_as_root("ipp");
      ipp_as_user.user = user;
      ipp_as_user.group = group;
      ipp_in_chain.function = cfFilterRunAsUser;
      ipp_in_chain.parameters = &ipp_as_user;
#endif // HAVE_CFFILTERRUNASUSER

      filter_chain = cupsArrayNew(NULL, NULL);
      if (first_filter)
	cupsArrayAdd(filter_chain, &pdf_in_chain);
      cupsArrayAdd(filter_chain, &universal_in_chain);
      cupsArrayAdd(filter_chain, &ipp_in_chain);

      // DEVICE_URI environment variable
      setenv("DEVICE_URI", printer_uri, 1);

      // FINAL_CONTENT_TYPE environment variable
      setenv("FINAL_CONTENT_TYPE", document_format, 1);

      // We call the IPP CUPS backend at the end of the chain, so we have
      // no output
      nullfd = open("/dev/null", O_WRONLY);

      // Call the filter chain to run the needed filters and the backend
      retval = cfFilterChain(fd, nullfd, fd != 0 ? 1 : 0, &filter_data,
			     filter_chain);

      cfFilterCloseBackAndSidePipes(&filter_data);

      // Clean up
      if (ipp_backend_params.envp)
      {
	for (i = 0; ipp_backend_params.envp[i]; i ++)
	  free(ipp_backend_params.envp[i]);
	free(ipp_backend_params.envp);
      }
      cupsArrayDelete(filter_chain);
      ippDelete(response);

      ppdFilterFreePPDFile(&filter_data);

      if (retval)
      {
	// If the IPP backend reports that the job got canceled at the
	// printer, cancel the job instead of letting CUPS retry it.
	// Other exit statuses stay CUPS_BACKEND_FAILED, as one failing
	// destination should not, for example, stop the whole queue.
	// Older libcupsfilters versions always return 1 here.
	if (retval == CUPS_BACKEND_CANCEL)
	{
	  fprintf(stderr, "INFO: Job canceled at the printer.\n");
	  return (CUPS_BACKEND_CANCEL);
	}
	fprintf(stderr, "ERROR: Job processing failed.\n");
	return (CUPS_BACKEND_FAILED);
      }
    }
  }
  else if (argc != 1)
  {
    fprintf(stderr,
	    "Usage: %s job-id user title copies options [file]\n",
	    argv[0]);
    return (CUPS_BACKEND_FAILED);
  }

  //
  // No discovery mode at all for this backend
  //

  return (CUPS_BACKEND_OK);
}


//
// 'filter_with_ppd()' - Filter function which runs pdftopdf or imagetopdf
//                       with the PPD file of the queue loaded, as
//                       ppdFilterCUPSWrapper() does for a filter of CUPS.
//

static int				// O - Exit status of the filter
filter_with_ppd(int inputfd,		// I - File descriptor input stream
		int outputfd,		// I - File descriptor output stream
		int inputseekable,	// I - Is input stream seekable?
		cf_filter_data_t *data,	// I - Job and printer data
		void *parameters)	// I - Filter function to run
{
  cf_filter_function_t filter = *((cf_filter_function_t *)parameters);
  int loaded = (cfFilterDataGetExt(data, PPD_FILTER_DATA_EXT) != NULL);
					// PPD loaded by main() already?
  ipp_t *dest_attrs;			// Attributes of the destination
  ipp_attribute_t *attr;
  const char *val;
  int i;
  static const char * const ready[] = { "media-ready", "media-col-ready" };


  // What we change in the filter data here only this filter sees, as
  // cfFilterChain() runs each filter function in a process of its own.

  // This filter logs the pages for the page counters of the job. Left
  // to itself libppd searches the PPD for the format of the destination
  // printer and turns the logging off when it is not there. If main()
  // has loaded the PPD, libppd has put its own choice into the option by
  // then, so the logging is turned on whatever the option says.
  val = cupsGetOption("pdf-filter-page-logging", data->num_options,
		      data->options);
  if (loaded || !val || !strcasecmp(val, "auto"))
    data->num_options = cupsAddOption("pdf-filter-page-logging", "On",
				      data->num_options, &(data->options));

  // Load the PPD as the filters of CUPS do it (ppdFilterCUPSWrapper()):
  // libppd makes printer attributes and options for the filter from the
  // PPD and the options of the job, so the filter works with the
  // defaults which the user set on the queue. If the destination
  // printer could not be polled, main() has loaded the PPD already.
  // Without a PPD which can be loaded the filter works from the
  // attributes of the destination printer.
  if (!loaded)
  {
    dest_attrs = data->printer_attrs;
    data->printer_attrs = NULL;
    if (ppdFilterLoadPPDFile(data, getenv("PPD")) < 0)
      data->printer_attrs = dest_attrs;
    else
    {
      // Which paper is loaded only the destination printer knows
      for (i = 0; i < (int)(sizeof(ready) / sizeof(ready[0])); i ++)
	if ((attr = ippFindAttribute(dest_attrs, ready[i],
				     IPP_TAG_ZERO)) != NULL)
	{
	  ippDeleteAttribute(data->printer_attrs,
			     ippFindAttribute(data->printer_attrs, ready[i],
					      IPP_TAG_ZERO));
	  ippCopyAttribute(data->printer_attrs, attr, 0);
	}
    }
  }

  // By the PPD of the whole queue libppd also told the filter whether
  // the printer makes the copies. The IPP backend of CUPS passes the
  // copies on to a printer which reports "media-col-supported" only
  // along with PDF and (CUPS 2.4.17 and newer) PCLm, so for any other
  // format of the destination printer the filter has to make them.
  // Without these options it decides by the format.
  //
  // PostScript made with the PPD which main() has loaded is the
  // exception: pstops of libppd then runs at the end of the chain and
  // makes the copies. pdftopdf tells it in the PDF which part of that
  // it has done already. imagetopdf does not, so it has to leave the
  // copies and their collation to pstops.
  if (loaded && data->final_content_type &&
      strcasestr(data->final_content_type, "postscript"))
  {
    if (filter == ppdFilterImageToPDF)
    {
      data->num_options = cupsAddOption("hardware-copies", "true",
					data->num_options, &(data->options));
      data->num_options = cupsAddOption("hardware-collate", "true",
					data->num_options, &(data->options));
    }
  }
  else if (!data->final_content_type ||
	   (!strcasestr(data->final_content_type, "pdf") &&
	    strcasecmp(data->final_content_type, "application/PCLm")))
  {
    data->num_options = cupsRemoveOption("hardware-copies",
					 data->num_options, &(data->options));
    data->num_options = cupsRemoveOption("hardware-collate",
					 data->num_options, &(data->options));
  }

  return (filter(inputfd, outputfd, inputseekable, data, NULL));
}


//
// 'sigterm_handler()' - Handle termination signals.
//

static void
sigterm_handler(int sig)		// I - Signal number (unused)
{
  (void)sig;

  if (job_canceled)
    _exit(CUPS_BACKEND_OK);
  else
    job_canceled = 1;
}


#ifdef HAVE_CFFILTERRUNASUSER
//
// 'backend_runs_as_root()' - Check whether cupsd would run the given
//                            backend as root: only if it is not
//                            writable by group or others and not
//                            executable by others.
//

static int				// O - 1 if root, 0 otherwise
backend_runs_as_root(const char *backend) // I - Backend name
{
  const char	*serverbin;		// CUPS_SERVERBIN directory
  char		filename[1024];		// Backend executable
  struct stat	info;			// Backend file information


  if ((serverbin = getenv("CUPS_SERVERBIN")) == NULL)
    serverbin = CUPS_SERVERBIN;
  snprintf(filename, sizeof(filename), "%s/backend/%s", serverbin, backend);

  if (stat(filename, &info))
    return (0);

  return (!(info.st_mode & (S_IWGRP | S_IWOTH | S_IXOTH)));
}


//
// 'get_cups_user()' - Get the user and group which cupsd runs filters
//                     as, from the "User" and "Group" directives of
//                     cups-files.conf, "lp" by default.
//

static int				// O - 0 on success, -1 on error
get_cups_user(uid_t *user,		// O - User ID
	      gid_t *group)		// O - Group ID
{
  const char	*serverroot;		// CUPS_SERVERROOT directory
  char		filename[1024],		// cups-files.conf
		line[1024],		// Line from cups-files.conf
		*value,			// Value of the directive
		username[256] = "lp",	// User name or ID
		groupname[256] = "lp";	// Group name or ID
  int		linenum = 0;		// Line number in cups-files.conf
  cups_file_t	*fp;			// cups-files.conf
  struct passwd	*pw;			// User information
  struct group	*gr;			// Group information


  if ((serverroot = getenv("CUPS_SERVERROOT")) == NULL)
    serverroot = CUPS_SERVERROOT;
  snprintf(filename, sizeof(filename), "%s/cups-files.conf", serverroot);

  if ((fp = cupsFileOpen(filename, "r")) != NULL)
  {
    while (cupsFileGetConf(fp, line, sizeof(line), &value, &linenum))
    {
      if (!value)
	continue;
      if (!strcasecmp(line, "User"))
	snprintf(username, sizeof(username), "%s", value);
      else if (!strcasecmp(line, "Group"))
	snprintf(groupname, sizeof(groupname), "%s", value);
    }
    cupsFileClose(fp);
  }

  if (isdigit(username[0] & 255))
    *user = (uid_t)strtoul(username, NULL, 10);
  else if ((pw = getpwnam(username)) != NULL)
    *user = pw->pw_uid;
  else
  {
    fprintf(stderr, "DEBUG: Unknown User \"%s\" in %s.\n", username,
	    filename);
    return (-1);
  }

  if (*user == 0)
  {
    fprintf(stderr, "DEBUG: Will not use User %s (UID=0) from %s.\n",
	    username, filename);
    return (-1);
  }

  if (isdigit(groupname[0] & 255))
    *group = (gid_t)strtoul(groupname, NULL, 10);
  else if ((gr = getgrnam(groupname)) != NULL)
    *group = gr->gr_gid;
  else
  {
    fprintf(stderr, "DEBUG: Unknown Group \"%s\" in %s.\n", groupname,
	    filename);
    return (-1);
  }

  fprintf(stderr, "DEBUG: Filters run as user %s (%d), group %s (%d).\n",
	  username, (int)*user, groupname, (int)*group);

  return (0);
}
#endif // HAVE_CFFILTERRUNASUSER
